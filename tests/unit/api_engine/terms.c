/* Decimals, RDF literals and blank nodes read from batches and value readers, with their text. */
#include "engine_test.h"

static bool run_sparql(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    bool ok = cn_prepare(conn, CN_LANG_SPARQL, text, strlen(text), 0, &stmt, nullptr) == CN_OK;
    ok = ok && cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_close(result) == CN_OK;
    return cn_stmt_close(stmt) == CN_OK && ok;
}

static bool same(const void *bytes, uint64_t len, const char *want)
{
    return len == strlen(want) && (len == 0 || memcmp(bytes, want, len) == 0);
}

static bool text_is(const cn_value *value, uint32_t style, const char *want)
{
    char buf[128];
    uint32_t n = 0;
    uint8_t done = 0;
    return cn_value_text(value, style, 0, buf, sizeof buf, &n, &done) == CN_OK && done == 1 && same(buf, n, want);
}

static bool decimal_is(const cn_value *value, const char *digits, int64_t scale, uint8_t negative)
{
    return value->type == CN_TYPE_DECIMAL && value->flags == 0 &&
           same(value->u.decimal.digits, value->u.decimal.digits_len, digits) && value->u.decimal.scale == scale &&
           value->u.decimal.negative == negative;
}

static bool literal_is(const cn_value *value, const char *lexical, const char *datatype, const char *lang)
{
    return value->type == CN_TYPE_RDF_TERM && value->u.term.kind == CN_RDF_LITERAL &&
           same(value->u.term.lexical, value->u.term.lexical_len, lexical) &&
           same(value->u.term.datatype, value->u.term.datatype_len, datatype) &&
           same(value->u.term.lang, value->u.term.lang_len, lang) && value->u.term.direction == CN_RDF_DIR_NONE;
}

/* Quads written before and after a reopen, where the second batch names a datatype that the first did not. Every term
 * reads with its parts: twice from the same cell, through a reader, and as text. */
CN_TEST(u_api_engine_rdf_values)
{
    static const char LANG_STRING[] = "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value = {0}, again = {0};
    uint32_t rows = 0;
    scratch_path(path, sizeof path, "rdf_values");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(run_sparql(conn,
                        "INSERT DATA { <http://a> <http://p1> \"12.50\"^^<http://www.w3.org/2001/XMLSchema#decimal> "
                        ". <http://a> <http://p2> \"x\"^^<http://t/y> . <http://a> <http://p3> \"hi\"@en . "
                        "<http://a> <http://p4> _:b1 }"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(run_sparql(conn,
                        "INSERT DATA { <http://a> <http://p5> \"-0.5\"^^<http://www.w3.org/2001/XMLSchema#decimal> "
                        ". <http://a> <http://p6> \"z\\\"q\"^^<http://t/w> }"));
    const char *select = "SELECT ?o WHERE { <http://a> ?p ?o } ORDER BY ?p";
    CN_CHECK(cn_prepare(conn, CN_LANG_SPARQL, select, strlen(select), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_rows(batch, &rows) == CN_OK && rows == 6);

    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && decimal_is(&value, "1250", 2, 0));
    CN_CHECK(text_is(&value, CN_TEXT_PLAIN, "12.50") && text_is(&value, CN_TEXT_JSON, "12.50"));
    CN_CHECK(cn_batch_value(batch, 0, 0, &again) == CN_OK && again.u.decimal.digits == value.u.decimal.digits);
    CN_CHECK(cn_batch_value(batch, 0, 1, &value) == CN_OK && literal_is(&value, "x", "http://t/y", ""));
    CN_CHECK(text_is(&value, CN_TEXT_PLAIN, "x") && text_is(&value, CN_TEXT_JSON, "\"x\""));
    CN_CHECK(cn_batch_value(batch, 0, 2, &value) == CN_OK && literal_is(&value, "hi", LANG_STRING, "en"));
    CN_CHECK(cn_batch_value(batch, 0, 3, &value) == CN_OK && value.type == CN_TYPE_RDF_TERM &&
             value.u.term.kind == CN_RDF_BLANK && value.u.term.lexical_len > 1 && value.u.term.lexical[0] == 'b');
    char label[32] = "_:";
    memcpy(label + 2, value.u.term.lexical, value.u.term.lexical_len);
    CN_CHECK(text_is(&value, CN_TEXT_PLAIN, label));
    CN_CHECK(cn_batch_value(batch, 0, 4, &value) == CN_OK && decimal_is(&value, "5", 1, 1));
    CN_CHECK(text_is(&value, CN_TEXT_PLAIN, "-0.5"));
    CN_CHECK(cn_batch_value(batch, 0, 5, &value) == CN_OK && literal_is(&value, "z\"q", "http://t/w", ""));
    CN_CHECK(text_is(&value, CN_TEXT_JSON, "\"z\\\"q\""));

    // The reader lends the same parts, until its next call.
    for (uint32_t row = 0; row < 2; row++) {
        cn_value_reader reader;
        cn_value_event event = 0;
        CN_CHECK(cn_value_reader_open(batch, 0, row, &reader, nullptr) == CN_OK);
        CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_SCALAR);
        CN_CHECK(row == 0 ? decimal_is(&value, "1250", 2, 0) : literal_is(&value, "x", "http://t/y", ""));
        CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_END);
        CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    }
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);

    // Host decimals as text: plain down to an adjusted exponent of -6, otherwise scientific.
    const struct {
        const char *digits;
        int64_t scale;
        uint8_t negative;
        const char *text;
    } cases[] = {{"5", 6, 0, "0.000005"}, {"5", 7, 0, "5E-7"},      {"12", -3, 0, "1.2E+4"}, {"0", 2, 0, "0.00"},
                 {"123", 0, 1, "-123"},   {"123", 5, 0, "0.00123"}, {"0", -2, 0, "0E+2"}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        value = (cn_value){.type = CN_TYPE_DECIMAL};
        value.u.decimal.digits = cases[i].digits;
        value.u.decimal.digits_len = strlen(cases[i].digits);
        value.u.decimal.scale = cases[i].scale;
        value.u.decimal.negative = cases[i].negative;
        CN_CHECK(text_is(&value, CN_TEXT_PLAIN, cases[i].text));
    }
    value.u.decimal.digits = "012";
    value.u.decimal.digits_len = 3;
    char buf[8];
    uint32_t n = 0;
    uint8_t done = 0;
    CN_CHECK(cn_value_text(&value, CN_TEXT_PLAIN, 0, buf, sizeof buf, &n, &done) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

static cn_value host_decimal(const char *digits, int64_t scale, uint8_t negative)
{
    cn_value value = {.type = CN_TYPE_DECIMAL};
    value.u.decimal.digits = digits;
    value.u.decimal.digits_len = strlen(digits);
    value.u.decimal.scale = scale;
    value.u.decimal.negative = negative;
    return value;
}

/* Decimals, vectors and blank nodes bound by cn_bind_value and by a value writer come back as cn_batch_value gives
 * them. A digit string with a leading zero, a nonzero pad, and a literal with both a datatype and a language are
 * refused. */
CN_TEST(u_api_engine_bind_terms)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value_writer writer;
    cn_value value = {0};
    const float elements[3] = {1.5f, -2.0f, 0.25f};
    static float wide[300];
    scratch_path(path, sizeof path, "bind_terms");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    const char *text = "RETURN $d AS d, $v AS v, $b AS b, $l AS l";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    cn_value decimal = host_decimal("123456789012345678901", 3, 1);
    CN_CHECK(cn_bind_value(stmt, "d", 1, &decimal) == CN_OK);
    cn_value vector = {.type = CN_TYPE_VECTOR};
    vector.u.vector.element = CN_VEC_F32;
    vector.u.vector.dim = 3;
    vector.u.vector.data = elements;
    CN_CHECK(cn_bind_value(stmt, "v", 1, &vector) == CN_OK);
    cn_value blank = {.type = CN_TYPE_RDF_TERM};
    blank.u.term.kind = CN_RDF_BLANK;
    blank.u.term.lexical = (const uint8_t *)"b42";
    blank.u.term.lexical_len = 3;
    CN_CHECK(cn_bind_value(stmt, "b", 1, &blank) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "l", 1, &writer) == CN_OK);
    cn_value small = host_decimal("5", 1, 0);
    CN_CHECK(cn_value_writer_begin(writer, CN_VE_LIST_BEGIN) == CN_OK &&
             cn_value_writer_scalar(writer, &small) == CN_OK && cn_value_writer_scalar(writer, &vector) == CN_OK &&
             cn_value_writer_end(writer) == CN_OK);

    cn_value zone = {.type = CN_TYPE_DATETIME, .u.temporal = {.zone = "Bad/Zone", .zone_len = 8}};
    CN_CHECK(cn_bind_value(stmt, "d", 1, &zone) == CN_ERR_UNKNOWN_ZONE);
    cn_value bad = host_decimal("012", 0, 0);
    CN_CHECK(cn_bind_value(stmt, "d", 1, &bad) == CN_ERR_ARGUMENT);
    bad = host_decimal("12", 0, 0);
    bad.u.decimal.pad[3] = 1;
    CN_CHECK(cn_bind_value(stmt, "d", 1, &bad) == CN_ERR_ARGUMENT);
    cn_value literal = {.type = CN_TYPE_RDF_TERM};
    literal.u.term.kind = CN_RDF_LITERAL;
    literal.u.term.datatype = (const uint8_t *)"http://t/x";
    literal.u.term.datatype_len = 10;
    literal.u.term.lang = (const uint8_t *)"en";
    literal.u.term.lang_len = 2;
    CN_CHECK(cn_bind_value(stmt, "d", 1, &literal) == CN_ERR_ARGUMENT);
    cn_value long_vector = vector;
    long_vector.u.vector.dim = 300;
    long_vector.u.vector.data = wide;
    CN_CHECK(cn_bind_value(stmt, "v", 1, &long_vector) == CN_OK && cn_bind_value(stmt, "v", 1, &vector) == CN_OK);

    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && decimal_is(&value, "123456789012345678901", 3, 1));
    CN_CHECK(text_is(&value, CN_TEXT_PLAIN, "-123456789012345678.901"));
    CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK && value.type == CN_TYPE_VECTOR &&
             value.u.vector.element == CN_VEC_F32 && value.u.vector.dim == 3 &&
             memcmp(value.u.vector.data, elements, sizeof elements) == 0);
    CN_CHECK(cn_batch_value(batch, 2, 0, &value) == CN_OK && value.type == CN_TYPE_RDF_TERM &&
             value.u.term.kind == CN_RDF_BLANK && same(value.u.term.lexical, value.u.term.lexical_len, "b42"));
    cn_value_reader reader;
    cn_value_event event = 0;
    CN_CHECK(cn_value_reader_open(batch, 3, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_LIST_BEGIN);
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_SCALAR &&
             decimal_is(&value, "5", 1, 0));
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_SCALAR &&
             value.type == CN_TYPE_VECTOR && value.u.vector.dim == 3);
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_LIST_END);
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* A bound list that holds a 2,000-byte string, read back as a cell and through a value reader, with the long item read
 * through its lob. */
CN_TEST(u_api_engine_bind_long_item)
{
    static char big[2000];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value_writer writer;
    cn_value value = {0};
    memset(big, 'y', sizeof big);
    scratch_path(path, sizeof path, "bind_long_item");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    const char *text = "RETURN $a AS a";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "a", 1, &writer) == CN_OK);
    cn_value small = {.type = CN_TYPE_STRING}, large = {.type = CN_TYPE_STRING};
    small.u.bytes.ptr = (const uint8_t *)"a";
    small.u.bytes.len = 1;
    large.u.bytes.ptr = (const uint8_t *)big;
    large.u.bytes.len = sizeof big;
    // The long item is streamed in two pieces, as the bindings write it.
    large.flags = CN_VALUE_LARGE;
    CN_CHECK(
        cn_value_writer_begin(writer, CN_VE_LIST_BEGIN) == CN_OK && cn_value_writer_scalar(writer, &small) == CN_OK &&
        cn_value_writer_scalar(writer, &large) == CN_OK && cn_value_writer_bytes(writer, big, 1000) == CN_OK &&
        cn_value_writer_bytes(writer, big + 1000, sizeof big - 1000) == CN_OK && cn_value_writer_end(writer) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_LIST);
    // Round 0 closes its reader inside the list, right after the item's lob, as a host that stops early does.
    for (int round = 0; round < 3; round++) {
        cn_value_reader reader;
        cn_value_event event = 0;
        cn_lob lob;
        uint64_t size = 0;
        cn_error err;
        CN_CHECK(cn_value_reader_open(batch, 0, 0, &reader, nullptr) == CN_OK);
        CN_CHECK(cn_value_reader_next(reader, &event, &value, &err) == CN_OK && event == CN_VE_LIST_BEGIN);
        CN_CHECK(cn_value_reader_next(reader, &event, &value, &err) == CN_OK && event == CN_VE_SCALAR &&
                 value.u.bytes.len == 1);
        CN_CHECK(cn_value_reader_next(reader, &event, &value, &err) == CN_OK && event == CN_VE_LARGE_SCALAR);
        CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_OK && cn_lob_size(lob, &size) == CN_OK && size == sizeof big);
        CN_CHECK(cn_lob_close(lob) == CN_OK);
        if (round == 0) {
            CN_CHECK(cn_value_reader_close(reader) == CN_OK);
            continue;
        }
        CN_CHECK(cn_value_reader_next(reader, &event, &value, &err) == CN_OK && event == CN_VE_LIST_END);
        CN_CHECK(cn_value_reader_next(reader, &event, &value, &err) == CN_OK && event == CN_VE_END);
        CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    }
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* Name parameter unbound itself in error. */
CN_TEST(u_api_engine_unbound_name)
{
    char path[CN_TEST_PATH], name[80];
    uint32_t n = 0;
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_error err;
    scratch_path(path, sizeof path, "unbound_name");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    const char *text = "RETURN $missing AS x";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    cn_status status = cn_execute(stmt, &result, &err);
    if (status == CN_OK) {
        cn_batch batch;
        status = cn_result_next(result, &batch, &err);
        CN_CHECK(cn_result_close(result) == CN_OK);
    }
    CN_CHECK(status == CN_ERR_SEMANTIC && cn_error_name(&err, name, sizeof name, &n) == CN_OK &&
             n == strlen("missing") && memcmp(name, "missing", n) == 0);
    CN_CHECK(strstr(cn_error_message(&err), "no bound value") != nullptr);
    CN_CHECK(cn_error_phase(&err) == CN_PHASE_COMPILE);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* A syntax error names the token at which it stopped and offers the keywords close to it. */
CN_TEST(u_api_engine_syntax_name)
{
    char path[CN_TEST_PATH], name[80];
    uint32_t n = 0;
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_error err;
    scratch_path(path, sizeof path, "syntax_name");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    const char *text = "RETRUN 1";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &err) == CN_ERR_SYNTAX);
    CN_CHECK(cn_error_kind(&err) == CN_DIAG_SYNTAX && cn_error_position(&err) == 0);
    CN_CHECK(cn_error_name(&err, name, sizeof name, &n) == CN_OK && n == 6 && memcmp(name, "RETRUN", 6) == 0);
    CN_CHECK(cn_error_suggestion(&err, 0, name, sizeof name, &n) == CN_OK && n == 6 && memcmp(name, "RETURN", 6) == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* A string of unknown length streamed in pieces, as the parameter itself and as a list item, and ended by
 * cn_value_writer_end. */
CN_TEST(u_api_engine_bind_unknown_length)
{
    static char big[70000];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value_writer writer;
    cn_value value = {0};
    memset(big, 'z', sizeof big);
    scratch_path(path, sizeof path, "bind_unknown_length");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    const char *text = "RETURN size($s) AS n, size($l[1]) AS m, $l[0] AS first";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    cn_value stream = {.type = CN_TYPE_STRING, .flags = CN_VALUE_LARGE};
    stream.u.bytes.len = UINT64_MAX;
    CN_CHECK(cn_bind_value_begin(stmt, "s", 1, &writer) == CN_OK && cn_value_writer_scalar(writer, &stream) == CN_OK);
    for (uint32_t at = 0; at < sizeof big; at += 7000) CN_CHECK(cn_value_writer_bytes(writer, big + at, 7000) == CN_OK);
    CN_CHECK(cn_value_writer_end(writer) == CN_OK);
    cn_value one = {.type = CN_TYPE_INT64};
    one.u.i64 = 1;
    CN_CHECK(cn_bind_value_begin(stmt, "l", 1, &writer) == CN_OK);
    CN_CHECK(cn_value_writer_begin(writer, CN_VE_LIST_BEGIN) == CN_OK && cn_value_writer_scalar(writer, &one) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(writer, &stream) == CN_OK && cn_value_writer_bytes(writer, "ab", 2) == CN_OK);
    CN_CHECK(cn_value_writer_end(writer) == CN_OK && cn_value_writer_end(writer) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.u.i64 == (int64_t)sizeof big);
    CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK && value.u.i64 == 2);
    CN_CHECK(cn_batch_value(batch, 2, 0, &value) == CN_OK && value.u.i64 == 1);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* The whole lob of a cell or of the reader's item, compared with want. */
static bool lob_is(cn_lob lob, const char *want, uint64_t len)
{
    static char got[8192];
    uint64_t size = 0;
    uint32_t n = 0;
    bool ok = cn_lob_size(lob, &size) == CN_OK && size == len && len <= sizeof got;
    for (uint64_t off = 0; ok && off < len; off += n) ok = cn_lob_read(lob, off, got + off, 997, &n, nullptr) == CN_OK;
    ok = ok && memcmp(got, want, len) == 0;
    return cn_lob_close(lob) == CN_OK && ok;
}

/* A decimal and a vector longer than an inline value bind through cn_bind_value and through a value writer. The
 * decimal's lob is its text, plain or with an exponent, and the vector's lob is its body. */
CN_TEST(u_api_engine_bind_large_scalars)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value_writer writer;
    cn_value_reader reader;
    cn_value_event event = 0;
    cn_value value = {0};
    cn_lob lob;
    static char digits[3001], plain[3003], sci[2600];
    static float elements[300];
    static uint8_t body[5 + sizeof elements];
    for (uint32_t i = 0; i < 3000; i++) digits[i] = (char)('1' + i % 9);
    for (uint32_t i = 0; i < 300; i++) elements[i] = 0.5f * (float)i;
    // -digits x 10^-2, and digits[0..2500) x 10^5 as d.ddd...E+2504.
    plain[0] = '-';
    memcpy(plain + 1, digits, 2998);
    plain[2999] = '.';
    memcpy(plain + 3000, digits + 2998, 2);
    sci[0] = digits[0];
    sci[1] = '.';
    memcpy(sci + 2, digits + 1, 2499);
    memcpy(sci + 2501, "E+2504", 6);
    body[0] = CN_VEC_F32;
    const uint32_t dim = 300;
    memcpy(body + 1, &dim, 4);
    memcpy(body + 5, elements, sizeof elements);
    scratch_path(path, sizeof path, "bind_large_scalars");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    const char *text = "RETURN $d AS d, $v AS v, $e AS e, $l AS l";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    cn_value decimal = {.type = CN_TYPE_DECIMAL};
    decimal.u.decimal = (typeof(decimal.u.decimal)){.digits = digits, .digits_len = 3000, .scale = 2, .negative = 1};
    cn_value exponent = {.type = CN_TYPE_DECIMAL};
    exponent.u.decimal = (typeof(exponent.u.decimal)){.digits = digits, .digits_len = 2500, .scale = -5};
    cn_value vector = {.type = CN_TYPE_VECTOR};
    vector.u.vector.element = CN_VEC_F32;
    vector.u.vector.dim = 300;
    vector.u.vector.data = elements;
    CN_CHECK(cn_bind_value(stmt, "d", 1, &decimal) == CN_OK && cn_bind_value(stmt, "v", 1, &vector) == CN_OK);
    CN_CHECK(cn_bind_value(stmt, "e", 1, &exponent) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "l", 1, &writer) == CN_OK);
    CN_CHECK(cn_value_writer_begin(writer, CN_VE_LIST_BEGIN) == CN_OK &&
             cn_value_writer_scalar(writer, &decimal) == CN_OK && cn_value_writer_scalar(writer, &vector) == CN_OK &&
             cn_value_writer_end(writer) == CN_OK);

    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_DECIMAL &&
             value.flags == CN_VALUE_LARGE);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK && lob_is(lob, plain, 3002));
    CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK && value.type == CN_TYPE_VECTOR &&
             value.flags == CN_VALUE_LARGE);
    CN_CHECK(cn_lob_open(batch, 1, 0, &lob, nullptr) == CN_OK && lob_is(lob, (const char *)body, sizeof body));
    CN_CHECK(cn_lob_open(batch, 2, 0, &lob, nullptr) == CN_OK && lob_is(lob, sci, 2507));
    CN_CHECK(cn_value_reader_open(batch, 3, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_LIST_BEGIN);
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_LARGE_SCALAR &&
             value.type == CN_TYPE_DECIMAL);
    CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_OK && lob_is(lob, plain, 3002));
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_LARGE_SCALAR &&
             value.type == CN_TYPE_VECTOR);
    CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_OK && lob_is(lob, (const char *)body, sizeof body));
    CN_CHECK(cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK && event == CN_VE_LIST_END);
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* RDF literals past inline values are read through their lob as lexical form, and so is a bound IRI. */
CN_TEST(u_api_engine_lob_rdf_literal)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value = {0};
    cn_lob lob;
    static char lexical[3000], text[3100];
    memset(lexical, 'k', sizeof lexical);
    const int len =
        snprintf(text, sizeof text, "SELECT ?x WHERE { BIND(\"%.*s\"@en AS ?x) }", (int)sizeof lexical, lexical);
    scratch_path(path, sizeof path, "lob_rdf_literal");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_SPARQL, text, (uint64_t)len, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_RDF_TERM &&
             value.flags == CN_VALUE_LARGE);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK && lob_is(lob, lexical, sizeof lexical));
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    cn_value iri = {.type = CN_TYPE_RDF_TERM};
    iri.u.term.kind = CN_RDF_IRI;
    iri.u.term.lexical = (const uint8_t *)lexical;
    iri.u.term.lexical_len = sizeof lexical;
    memcpy(lexical, "http://e/", 9);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN $i AS i", 14, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value(stmt, "i", 1, &iri) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_RDF_TERM &&
             value.flags == CN_VALUE_LARGE && value.u.term.kind == CN_RDF_IRI);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK && lob_is(lob, lexical, sizeof lexical));
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

static bool term_is(const cn_value *value, const char *lexical, const char *datatype, const char *lang)
{
    return value->type == CN_TYPE_RDF_TERM && value->u.term.kind == CN_RDF_LITERAL &&
           same(value->u.term.lexical, value->u.term.lexical_len, lexical) &&
           same(value->u.term.datatype, value->u.term.datatype_len, datatype) &&
           same(value->u.term.lang, value->u.term.lang_len, lang);
}

/* RDF literals bound by cn_bind_value: a datatype that no statement has interned yet gets its id when the statement
 * runs, on every execution. A language-tagged one reads back as rdf:langString. */
CN_TEST(u_api_engine_bind_literal)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value = {0};
    scratch_path(path, sizeof path, "bind_literal");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    const char *text = "RETURN $a AS a, $b AS b";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    cn_value typed = {.type = CN_TYPE_RDF_TERM};
    typed.u.term.kind = CN_RDF_LITERAL;
    typed.u.term.lexical = (const uint8_t *)"12";
    typed.u.term.lexical_len = 2;
    typed.u.term.datatype = (const uint8_t *)"http://example.org/t/fresh";
    typed.u.term.datatype_len = 26;
    cn_value tagged = {.type = CN_TYPE_RDF_TERM};
    tagged.u.term.kind = CN_RDF_LITERAL;
    tagged.u.term.lexical = (const uint8_t *)"hi";
    tagged.u.term.lexical_len = 2;
    tagged.u.term.lang = (const uint8_t *)"en";
    tagged.u.term.lang_len = 2;
    CN_CHECK(cn_bind_value(stmt, "a", 1, &typed) == CN_OK && cn_bind_value(stmt, "b", 1, &tagged) == CN_OK);
    for (int round = 0; round < 2; round++) {
        CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
        CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK &&
                 term_is(&value, "12", "http://example.org/t/fresh", ""));
        CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK &&
                 term_is(&value, "hi", "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString", "en"));
        CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK);
    }
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* Decimals at scales of ±2^62 bind, come back, and print with an exponent. */
CN_TEST(u_api_engine_decimal_far_scales)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value = {0};
    scratch_path(path, sizeof path, "decimal_far_scales");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    const char *text = "RETURN $s AS s, $b AS b";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    cn_value small = host_decimal("1", INT64_C(1) << 62, 0);
    cn_value big = host_decimal("25", -(INT64_C(1) << 62), 1);
    CN_CHECK(cn_bind_value(stmt, "s", 1, &small) == CN_OK && cn_bind_value(stmt, "b", 1, &big) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && decimal_is(&value, "1", INT64_C(1) << 62, 0));
    CN_CHECK(text_is(&value, CN_TEXT_PLAIN, "1E-4611686018427387904"));
    CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK && decimal_is(&value, "25", -(INT64_C(1) << 62), 1));
    CN_CHECK(text_is(&value, CN_TEXT_PLAIN, "-2.5E+4611686018427387905"));
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

static cn_value literal_of(const char *lexical, uint64_t len, const char *datatype, const char *lang)
{
    cn_value value = {.type = CN_TYPE_RDF_TERM};
    value.u.term.kind = CN_RDF_LITERAL;
    value.u.term.lexical = (const uint8_t *)lexical;
    value.u.term.lexical_len = (uint32_t)len;
    value.u.term.datatype = (const uint8_t *)datatype;
    value.u.term.datatype_len = (uint16_t)strlen(datatype);
    value.u.term.lang = (const uint8_t *)lang;
    value.u.term.lang_len = (uint16_t)strlen(lang);
    return value;
}

static bool next_is(cn_value_reader reader, cn_value_event want, cn_value *value)
{
    cn_value_event event = 0;
    return cn_value_reader_next(reader, &event, value, nullptr) == CN_OK && event == want;
}

enum { MANY_LITERALS = 300 };

/* The value of $v in column col: the map {a: [x, y, z], b: w} of four literals, or MANY_LITERALS of them in a list
 * that passes an inline value, each with the datatype its index names. */
static bool literals_read(cn_batch batch, uint32_t col, bool many)
{
    cn_value_reader reader;
    cn_value value = {0};
    char lexical[8];
    bool ok = cn_value_reader_open(batch, col, 0, &reader, nullptr) == CN_OK;
    if (many) {
        ok = ok && next_is(reader, CN_VE_LIST_BEGIN, &value);
        for (int i = 0; ok && i < MANY_LITERALS; i++) {
            snprintf(lexical, sizeof lexical, "v%03d", i);
            ok = next_is(reader, CN_VE_SCALAR, &value) &&
                 term_is(&value, lexical, i % 2 ? "http://example.org/t/odd" : "http://example.org/t/even", "");
        }
        ok = ok && next_is(reader, CN_VE_LIST_END, &value);
    } else {
        ok = ok && next_is(reader, CN_VE_MAP_BEGIN, &value) && next_is(reader, CN_VE_MAP_KEY, &value) &&
             next_is(reader, CN_VE_LIST_BEGIN, &value) && next_is(reader, CN_VE_SCALAR, &value) &&
             term_is(&value, "1", "http://example.org/t/one", "") && next_is(reader, CN_VE_SCALAR, &value) &&
             term_is(&value, "chat", "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString", "fr") &&
             next_is(reader, CN_VE_SCALAR, &value) && term_is(&value, "2", "http://example.org/t/two", "") &&
             next_is(reader, CN_VE_LIST_END, &value) && next_is(reader, CN_VE_MAP_KEY, &value) &&
             next_is(reader, CN_VE_SCALAR, &value) && term_is(&value, "3", "http://example.org/t/one", "") &&
             next_is(reader, CN_VE_MAP_END, &value);
    }
    ok = ok && next_is(reader, CN_VE_END, &value);
    return cn_value_reader_close(reader) == CN_OK && ok;
}

static cn_status write_literals(cn_value_writer w, int count)
{
    cn_status status = cn_value_writer_begin(w, CN_VE_LIST_BEGIN);
    for (int i = 0; status == CN_OK && i < count; i++) {
        char lexical[8];
        snprintf(lexical, sizeof lexical, "v%03d", i);
        const cn_value item =
            literal_of(lexical, 4, i % 2 ? "http://example.org/t/odd" : "http://example.org/t/even", "");
        status = cn_value_writer_scalar(w, &item);
    }
    return status == CN_OK ? cn_value_writer_end(w) : status;
}

static cn_status host_literals(cn_fn_ctx *ctx, const cn_value *args, uint32_t, cn_value *)
{
    cn_value_writer w;
    cn_status status = cn_fn_result_writer(ctx, &w);
    if (status != CN_OK) return status;
    return write_literals(w, args[0].u.boolean ? MANY_LITERALS : 1);
}

/* RDF literals written through cn_value_writer, both inline and in a value longer than an inline one, and one bound
 * by cn_bind_value whose lexical form is longer than an inline value. Each run interns the datatypes and reads them
 * back. */
CN_TEST(u_api_engine_literal_writer)
{
    static char big[5000];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value_writer w;
    cn_value value = {0};
    cn_lob lob;
    memset(big, 'z', sizeof big);
    scratch_path(path, sizeof path, "literal_writer");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    static const char sig[] = "test.terms(many :: BOOLEAN) :: LIST OF ANY";
    const cn_function_def fn = {
        .struct_size = sizeof fn, .signature = sig, .signature_len = sizeof sig - 1, .call = host_literals};
    CN_CHECK(cn_register_function(database, &fn, nullptr) == CN_OK);
    const char *host = "RETURN test.terms(true) AS a, test.terms(false)[0] AS b";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, host, strlen(host), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(literals_read(batch, 0, true));
    CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK && term_is(&value, "v000", "http://example.org/t/even", ""));
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);

    const char *text = "RETURN $m AS m, $l AS l, $g AS g";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    const cn_value x = literal_of("1", 1, "http://example.org/t/one", "");
    const cn_value y = literal_of("chat", 4, "", "fr");
    const cn_value z = literal_of("2", 1, "http://example.org/t/two", "");
    const cn_value v = literal_of("3", 1, "http://example.org/t/one", "");
    CN_CHECK(cn_bind_value_begin(stmt, "m", 1, &w) == CN_OK && cn_value_writer_begin(w, CN_VE_MAP_BEGIN) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_MAP_KEY) == CN_OK && cn_value_writer_bytes(w, "a", 1) == CN_OK &&
             cn_value_writer_end(w) == CN_OK && cn_value_writer_begin(w, CN_VE_LIST_BEGIN) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &x) == CN_OK && cn_value_writer_scalar(w, &y) == CN_OK &&
             cn_value_writer_scalar(w, &z) == CN_OK && cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_MAP_KEY) == CN_OK && cn_value_writer_bytes(w, "b", 1) == CN_OK &&
             cn_value_writer_end(w) == CN_OK && cn_value_writer_scalar(w, &v) == CN_OK);
    // Closing the root binds the value and closes the writer.
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "l", 1, &w) == CN_OK && write_literals(w, MANY_LITERALS) == CN_OK);
    const cn_value large = literal_of(big, sizeof big, "http://example.org/t/big", "");
    CN_CHECK(cn_bind_value(stmt, "g", 1, &large) == CN_OK);
    for (int round = 0; round < 2; round++) {
        CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
        CN_CHECK(literals_read(batch, 0, false) && literals_read(batch, 1, true));
        CN_CHECK(cn_batch_value(batch, 2, 0, &value) == CN_OK && value.type == CN_TYPE_RDF_TERM &&
                 value.flags == CN_VALUE_LARGE);
        CN_CHECK(cn_lob_open(batch, 2, 0, &lob, nullptr) == CN_OK && lob_is(lob, big, sizeof big));
        CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK);
    }
    // A plain value bound again in its place carries no literal.
    const cn_value seven = {.type = CN_TYPE_INT64, .u.i64 = 7};
    CN_CHECK(cn_bind_value(stmt, "l", 1, &seven) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 && value.u.i64 == 7);
    CN_CHECK(literals_read(batch, 0, false));
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}
