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

/* Quads written before and after a reopen, the second batch naming a datatype the first did not: every term reads
 * with its parts, twice from the same cell, through a reader, and as text. */
CN_TEST(u_api_engine_rdf_values)
{
    static const char LANG_STRING[] = "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString";
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value = {0}, again = {0};
    uint32_t rows = 0;
    scratch_path(path, sizeof path, "rdf_values");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(run_sparql(conn, "INSERT DATA { <http://a> <http://p1> \"12.50\"^^<http://www.w3.org/2001/XMLSchema#decimal> "
                              ". <http://a> <http://p2> \"x\"^^<http://t/y> . <http://a> <http://p3> \"hi\"@en . "
                              "<http://a> <http://p4> _:b1 }"));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(run_sparql(conn, "INSERT DATA { <http://a> <http://p5> \"-0.5\"^^<http://www.w3.org/2001/XMLSchema#decimal> "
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

    // Host decimals as text: plain down to an adjusted exponent of -6, else scientific.
    const struct {
        const char *digits;
        int64_t scale;
        uint8_t negative;
        const char *text;
    } cases[] = {{"5", 6, 0, "0.000005"},  {"5", 7, 0, "5E-7"},      {"12", -3, 0, "1.2E+4"}, {"0", 2, 0, "0.00"},
                 {"123", 0, 1, "-123"},     {"123", 5, 0, "0.00123"}, {"0", -2, 0, "0E+2"}};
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
    CN_CHECK(DeleteFileA(path) != 0);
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
 * them; a digit string with a leading zero, an RDF literal and a vector past an inline value are refused. */
CN_TEST(u_api_engine_bind_terms)
{
    char path[MAX_PATH];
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
    CN_CHECK(cn_value_writer_begin(writer, CN_VE_LIST_BEGIN) == CN_OK && cn_value_writer_scalar(writer, &small) == CN_OK &&
             cn_value_writer_scalar(writer, &vector) == CN_OK && cn_value_writer_end(writer) == CN_OK);

    cn_value bad = host_decimal("012", 0, 0);
    CN_CHECK(cn_bind_value(stmt, "d", 1, &bad) == CN_ERR_ARGUMENT);
    cn_value literal = {.type = CN_TYPE_RDF_TERM};
    literal.u.term.kind = CN_RDF_LITERAL;
    CN_CHECK(cn_bind_value(stmt, "d", 1, &literal) == CN_ERR_UNSUPPORTED);
    cn_value long_vector = vector;
    long_vector.u.vector.dim = 300;
    long_vector.u.vector.data = wide;
    CN_CHECK(cn_bind_value(stmt, "v", 1, &long_vector) == CN_ERR_UNSUPPORTED);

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
    CN_CHECK(DeleteFileA(path) != 0);
}

/* A bound list holding a 2,000-byte string, read back as cell and through a value reader, the long item through its
 * lob. */
CN_TEST(u_api_engine_bind_long_item)
{
    static char big[2000];
    char path[MAX_PATH];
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
    CN_CHECK(cn_value_writer_begin(writer, CN_VE_LIST_BEGIN) == CN_OK && cn_value_writer_scalar(writer, &small) == CN_OK &&
             cn_value_writer_scalar(writer, &large) == CN_OK && cn_value_writer_end(writer) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_LIST);
    for (int round = 0; round < 2; round++) {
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
        CN_CHECK(cn_value_reader_next(reader, &event, &value, &err) == CN_OK && event == CN_VE_LIST_END);
        CN_CHECK(cn_value_reader_next(reader, &event, &value, &err) == CN_OK && event == CN_VE_END);
        CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    }
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}

/* An unbound parameter names itself in the error. */
CN_TEST(u_api_engine_unbound_name)
{
    char path[MAX_PATH], name[80];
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
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}

/* A syntax error names the token it stopped at and offers the keywords close to it. */
CN_TEST(u_api_engine_syntax_name)
{
    char path[MAX_PATH], name[80];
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
    CN_CHECK(DeleteFileA(path) != 0);
}
