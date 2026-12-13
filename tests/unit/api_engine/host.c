/* Host registrations: table procedures and scalar functions called from statements. */
#include <stdlib.h>

#include "engine_test.h"

#define TRY(expr)                                                                                                      \
    do {                                                                                                               \
        const cn_status try_status = (expr);                                                                           \
        if (try_status != CN_OK) return try_status;                                                                    \
    } while (0)

/* Every row of a query as text, cells joined by | and rows ended by ;. A large cell is written as its length. */
static cn_status rows_text(cn_conn conn, const char *text, char *out, size_t cap)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    size_t used = 0;
    out[0] = 0;
    TRY(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr));
    cn_status status = cn_execute(stmt, &result, nullptr);
    while (status == CN_OK && (status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
        uint32_t rows = 0, cols = 0;
        status = cn_batch_rows(batch, &rows);
        if (status == CN_OK) status = cn_result_column_count(result, &cols);
        for (uint32_t row = 0; row < rows && status == CN_OK; row++) {
            for (uint32_t col = 0; col < cols && status == CN_OK; col++) {
                cn_value value;
                uint32_t n = 0;
                uint8_t done = 0;
                status = cn_batch_value(batch, col, row, &value);
                if (status == CN_OK && (value.flags & CN_VALUE_LARGE) != 0)
                    n = (uint32_t)snprintf(out + used, cap - used, "<%llu>", (unsigned long long)value.u.bytes.len);
                else if (status == CN_OK)
                    status = cn_value_text(&value, CN_TEXT_PLAIN, 0, out + used, (uint32_t)(cap - used), &n, &done);
                used += n;
                if (used + 2 >= cap) status = CN_ERR_INTERNAL;
                if (status == CN_OK) out[used++] = col + 1 < cols ? '|' : ';';
            }
        }
        out[used] = 0;
        cn_status released = cn_batch_release(batch);
        if (status == CN_OK) status = released;
    }
    if (status == CN_EOF) status = CN_OK;
    if (result.v != 0) (void)cn_result_close(result);
    (void)cn_stmt_close(stmt);
    return status;
}

static cn_value text_cell(const char *text)
{
    if (text == nullptr) return (cn_value){.type = CN_TYPE_NULL};
    cn_value value = {.type = CN_TYPE_STRING};
    value.u.bytes.ptr = (const uint8_t *)text;
    value.u.bytes.len = strlen(text);
    return value;
}

static cn_value int_cell(int64_t i)
{
    cn_value value = {.type = CN_TYPE_INT64};
    value.u.i64 = i;
    return value;
}

static cn_status add_procedure(cn_db database, const char *signature, const cn_value *cells, uint64_t rows,
                               cn_error *err)
{
    const cn_table_procedure_def def = {.struct_size = sizeof def,
                                        .signature = signature,
                                        .signature_len = strlen(signature),
                                        .cells = cells,
                                        .rows = rows};
    return cn_register_table_procedure(database, &def, err);
}

/* The openCypher TCK's procedure forms: rows matched on the arguments in table order, null matching null, a VOID
 * procedure passing its input rows, a 100,000-byte output cell, and the refusals of a registration. */
CN_TEST(u_api_engine_host_procedure)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    char out[512];
    scratch_path(path, sizeof path, "host_procedure");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);

    const cn_value cities[] = {text_cell("Andres"), int_cell(1), text_cell("Malmo"),  int_cell(46),
                               text_cell("Stefan"), int_cell(1), text_cell("Berlin"), int_cell(49),
                               text_cell("Stefan"), int_cell(2), text_cell("Munich"), int_cell(49),
                               text_cell("Petra"),  int_cell(1), text_cell("London"), int_cell(44)};
    CN_CHECK(add_procedure(database,
                           "test.my.proc(name :: STRING?, id :: INTEGER?) :: (city :: STRING?, country_code :: "
                           "INTEGER?)",
                           cities, 4, nullptr) == CN_OK);
    CN_CHECK(rows_text(conn, "CALL test.my.proc('Stefan', 1) YIELD city, country_code RETURN city, country_code", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "Berlin|49;") == 0);
    CN_CHECK(rows_text(conn, "UNWIND [2, 1] AS i CALL test.my.proc('Stefan', i) YIELD city RETURN city", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "Munich;Berlin;") == 0);
    CN_CHECK(rows_text(conn, "CALL test.my.proc('Nobody', 1) YIELD city RETURN city", out, sizeof out) == CN_OK &&
             strcmp(out, "") == 0);

    const cn_value nulls[] = {int_cell(1), text_cell("one"), text_cell(nullptr), text_cell("nix")};
    CN_CHECK(add_procedure(database, "test.null(in :: INTEGER?) :: (out :: STRING?)", nulls, 2, nullptr) == CN_OK);
    CN_CHECK(rows_text(conn, "CALL test.null(null) YIELD out RETURN out", out, sizeof out) == CN_OK &&
             strcmp(out, "nix;") == 0);

    CN_CHECK(add_procedure(database, "test.doNothing() :: VOID", nullptr, 0, nullptr) == CN_OK);
    CN_CHECK(rows_text(conn, "UNWIND [1, 2] AS x CALL test.doNothing() RETURN x", out, sizeof out) == CN_OK &&
             strcmp(out, "1;2;") == 0);

    enum : size_t { BIG = 100000 };
    char *big = malloc(BIG + 1);
    CN_CHECK(big != nullptr);
    memset(big, 'k', BIG);
    big[BIG] = 0;
    const cn_value large[] = {int_cell(7), text_cell(big)};
    CN_CHECK(add_procedure(database, "test.big(in :: INTEGER) :: (out :: STRING)", large, 1, nullptr) == CN_OK);
    free(big);
    CN_CHECK(rows_text(conn, "CALL test.big(7) YIELD out RETURN out, size(out) AS n", out, sizeof out) == CN_OK &&
             strcmp(out, "<100000>|100000;") == 0);

    cn_error err;
    CN_CHECK(add_procedure(database, "test.null(in :: INTEGER?) :: (out :: STRING?)", nulls, 2, &err) ==
             CN_ERR_ARGUMENT);
    const cn_value wrong[] = {text_cell("one"), text_cell("x")};
    CN_CHECK(add_procedure(database, "test.wrong(in :: INTEGER) :: (out :: STRING)", wrong, 1, &err) == CN_ERR_TYPE);
    CN_CHECK(add_procedure(database, "test.bad(in INTEGER) :: VOID", nullptr, 0, &err) == CN_ERR_SYNTAX);
    CN_CHECK(add_procedure(database, "test.scalar(in :: INTEGER) :: STRING", nullptr, 0, &err) == CN_ERR_ARGUMENT);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}

/* The argument twice, read in pieces when it is large, the result appended in pieces. */
static cn_status twice(cn_fn_ctx *ctx, const cn_value *args, uint32_t n, cn_value *out)
{
    (void)out;
    if (n != 1 || args[0].type != CN_TYPE_STRING) return cn_fn_error(ctx, CN_ERR_TYPE, "twice takes a string", 20);
    for (int round = 0; round < 2; round++) {
        if ((args[0].flags & CN_VALUE_LARGE) == 0) {
            TRY(cn_fn_result_append(ctx, args[0].u.bytes.ptr, (uint32_t)args[0].u.bytes.len));
            continue;
        }
        char piece[1024];
        uint32_t got = 0;
        for (uint64_t off = 0;; off += got) {
            TRY(cn_fn_arg_read(ctx, 0, off, piece, sizeof piece, &got));
            if (got == 0) break;
            TRY(cn_fn_result_append(ctx, piece, got));
        }
    }
    return CN_OK;
}

/* a + b, b defaulting to the user's number; a negative a fails with the host's message. */
static cn_status add(cn_fn_ctx *ctx, const cn_value *args, uint32_t n, cn_value *out)
{
    const int64_t *fallback = cn_fn_user(ctx);
    if (args[0].type == CN_TYPE_NULL) return CN_OK;
    if (args[0].u.i64 < 0) return cn_fn_error(ctx, CN_ERR_ARGUMENT, "a must not be negative", 22);
    *out = (cn_value){.type = CN_TYPE_INT64};
    out->u.i64 = args[0].u.i64 + (n > 1 ? args[1].u.i64 : *fallback);
    return CN_OK;
}

static cn_status wrong_type(cn_fn_ctx *ctx, const cn_value *args, uint32_t n, cn_value *out)
{
    (void)ctx, (void)args, (void)n;
    *out = (cn_value){.type = CN_TYPE_FLOAT64};
    return CN_OK;
}

static cn_status add_function(cn_db database, const char *signature, cn_status (*call)(cn_fn_ctx *, const cn_value *,
                                                                                      uint32_t, cn_value *),
                              void *user)
{
    const cn_function_def def = {.struct_size = sizeof def,
                                 .flags = CN_FN_DETERMINISTIC,
                                 .signature = signature,
                                 .signature_len = strlen(signature),
                                 .call = call,
                                 .user = user};
    return cn_register_function(database, &def, nullptr);
}

/* Scalar functions: a 100,000-byte argument read in pieces and a 200,000-byte result
 * appended, a default argument, the user pointer, null in and out, a failure with the host's message, a result of an
 * undeclared type, and a name registered twice. */
CN_TEST(u_api_engine_host_function)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    char out[512];
    static int64_t fallback = 10;
    scratch_path(path, sizeof path, "host_function");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(add_function(database, "test.twice(s :: STRING) :: STRING", twice, nullptr) == CN_OK);
    CN_CHECK(add_function(database, "test.add(a :: INTEGER?, b = 1 :: INTEGER) :: INTEGER?", add, &fallback) == CN_OK);
    CN_CHECK(add_function(database, "test.wrong() :: INTEGER", wrong_type, nullptr) == CN_OK);
    CN_CHECK(add_function(database, "test.add(a :: INTEGER) :: INTEGER", add, &fallback) == CN_ERR_ARGUMENT);

    CN_CHECK(rows_text(conn, "RETURN test.twice('ab') AS t, test.add(1, 2) AS s, test.add(5) AS d, test.add(null) AS n",
                       out, sizeof out) == CN_OK &&
             strcmp(out, "abab|3|15|null;") == 0);
    CN_CHECK(rows_text(conn, "UNWIND [1, 2, 3] AS i RETURN test.add(i, i) AS s", out, sizeof out) == CN_OK &&
             strcmp(out, "2;4;6;") == 0);

    enum : size_t { BIG = 100000 };
    const char head[] = "RETURN size(test.twice('", tail[] = "')) AS n";
    char *text = malloc(sizeof head + BIG + sizeof tail);
    CN_CHECK(text != nullptr);
    memcpy(text, head, sizeof head - 1);
    memset(text + sizeof head - 1, 'k', BIG);
    memcpy(text + sizeof head - 1 + BIG, tail, sizeof tail);
    CN_CHECK(rows_text(conn, text, out, sizeof out) == CN_OK && strcmp(out, "200000;") == 0);
    free(text);

    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_error err;
    const char *fails = "RETURN test.add(-1) AS s";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, fails, strlen(fails), 0, &stmt, nullptr) == CN_OK);
    cn_status status = cn_execute(stmt, &result, &err);
    if (status == CN_OK) {
        status = cn_result_next(result, &batch, &err);
        (void)cn_result_close(result);
    }
    CN_CHECK(status == CN_ERR_ARGUMENT && strstr(cn_error_message(&err), "a must not be negative") != nullptr);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(rows_text(conn, "RETURN test.wrong() AS w", out, sizeof out) == CN_ERR_TYPE);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}

/* test.series(n): rows (i, s) for i in 0..n-1, s a 2,000-byte string at i = 3 and "x" elsewhere; a row given back
 * with CN_EOF is offered again on the next call. A negative n fails in open, n = 13 fails in next. */
struct series {
    int64_t next, n;
};
static int opens, closes;
static char long_text[2000];

static cn_status series_open(cn_fn_ctx *ctx, void *state, const cn_value *args, uint32_t n)
{
    struct series *s = state;
    if (n != 1 || s->next != 0 || s->n != 0) return CN_ERR_INTERNAL;
    if (args[0].u.i64 < 0) return cn_fn_error(ctx, CN_ERR_ARGUMENT, "n must not be negative", 22);
    s->n = args[0].u.i64;
    opens++;
    return CN_OK;
}

static cn_status series_next(cn_fn_ctx *ctx, void *state, uint32_t *done)
{
    struct series *s = state;
    if (s->n == 13) return cn_fn_error(ctx, CN_ERR_IO, "thirteen", 8);
    for (; s->next < s->n; s->next++) {
        cn_value cells[2] = {int_cell(s->next), text_cell("x")};
        if (s->next == 3) cells[1].u.bytes = (typeof(cells[1].u.bytes)){(const uint8_t *)long_text, sizeof long_text};
        cn_status status = cn_fn_row(ctx, cells, 2);
        if (status == CN_EOF) return CN_OK;
        TRY(status);
    }
    *done = 1;
    return CN_OK;
}

static void series_close(void *state)
{
    (void)state;
    closes++;
}

static cn_status narrow_next(cn_fn_ctx *ctx, void *state, uint32_t *done)
{
    (void)state, (void)done;
    const cn_value one = int_cell(1);
    cn_value_writer writer;
    if (cn_fn_result_append(ctx, "x", 1) != CN_ERR_MISUSE || cn_fn_result_writer(ctx, &writer) != CN_ERR_MISUSE)
        return CN_ERR_INTERNAL;
    return cn_fn_row(ctx, &one, 1);
}

static cn_status row_in_scalar(cn_fn_ctx *ctx, const cn_value *args, uint32_t n, cn_value *out)
{
    (void)args, (void)n, (void)out;
    return cn_fn_row(ctx, nullptr, 0);
}

static cn_status add_table(cn_db database, const char *signature, uint32_t state_size,
                           cn_status (*next)(cn_fn_ctx *, void *, uint32_t *))
{
    const cn_table_function_def def = {.struct_size = sizeof def,
                                       .signature = signature,
                                       .signature_len = strlen(signature),
                                       .state_size = state_size,
                                       .open = series_open,
                                       .next = next,
                                       .close = series_close};
    return cn_register_table_function(database, &def, nullptr);
}

/* Table functions: rows across many batches, a large cell, a call per input row, a call stopped by LIMIT, failures
 * in open and next with the host's message, a row of the wrong width, cn_fn_row outside a table function, and the
 * refusals of a registration; every opened call is closed. */
CN_TEST(u_api_engine_host_table_function)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    char out[512];
    memset(long_text, 'z', sizeof long_text);
    scratch_path(path, sizeof path, "host_table_function");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    const char *series = "test.series(n :: INTEGER) :: (i :: INTEGER, s :: STRING)";
    CN_CHECK(add_table(database, series, sizeof(struct series), series_next) == CN_OK);
    CN_CHECK(rows_text(conn, "CALL test.series(5000) YIELD i, s RETURN count(*) AS c, sum(i) AS t, max(size(s)) AS m",
                       out, sizeof out) == CN_OK &&
             strcmp(out, "5000|12497500|2000;") == 0);
    CN_CHECK(rows_text(conn, "UNWIND [3, 0, 2] AS k CALL test.series(k) YIELD i RETURN k, i", out, sizeof out) ==
                 CN_OK &&
             strcmp(out, "3|0;3|1;3|2;2|0;2|1;") == 0);
    CN_CHECK(rows_text(conn, "CALL test.series(100000) YIELD i RETURN i LIMIT 2", out, sizeof out) == CN_OK &&
             strcmp(out, "0;1;") == 0);
    CN_CHECK(opens == 5 && closes == 5);

    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_error err;
    const char *fails[] = {"CALL test.series(-1) YIELD i RETURN i", "CALL test.series(13) YIELD i RETURN i"};
    const char *messages[] = {"n must not be negative", "thirteen"};
    const cn_status codes[] = {CN_ERR_ARGUMENT, CN_ERR_IO};
    for (int k = 0; k < 2; k++) {
        CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, fails[k], strlen(fails[k]), 0, &stmt, nullptr) == CN_OK);
        cn_status status = cn_execute(stmt, &result, &err);
        while (status == CN_OK && (status = cn_result_next(result, &batch, &err)) == CN_OK)
            (void)cn_batch_release(batch);
        if (result.v != 0) (void)cn_result_close(result);
        CN_CHECK(status == codes[k] && strstr(cn_error_message(&err), messages[k]) != nullptr);
        CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    }
    CN_CHECK(opens == 6 && closes == 6);

    CN_CHECK(add_table(database, "test.narrow(n :: INTEGER) :: (a :: INTEGER, b :: INTEGER)", sizeof(struct series),
                       narrow_next) == CN_OK);
    CN_CHECK(rows_text(conn, "CALL test.narrow(1) YIELD a RETURN a", out, sizeof out) == CN_ERR_ARGUMENT);
    CN_CHECK(opens == 7 && closes == 7);
    CN_CHECK(add_table(database, "test.badtype(n :: INTEGER) :: (a :: STRING)", sizeof(struct series),
                       narrow_next) == CN_OK);
    CN_CHECK(rows_text(conn, "CALL test.badtype(1) YIELD a RETURN a", out, sizeof out) == CN_ERR_TYPE);
    CN_CHECK(add_function(database, "test.rowfn() :: INTEGER", row_in_scalar, nullptr) == CN_OK);
    CN_CHECK(rows_text(conn, "RETURN test.rowfn() AS r", out, sizeof out) == CN_ERR_MISUSE);

    CN_CHECK(add_table(database, "test.zero() :: (a :: INTEGER)", 0, series_next) == CN_ERR_ARGUMENT);
    CN_CHECK(add_table(database, "test.big() :: (a :: INTEGER)", 4097, series_next) == CN_ERR_ARGUMENT);
    CN_CHECK(add_table(database, "test.scalar() :: INTEGER", 8, series_next) == CN_ERR_ARGUMENT);
    CN_CHECK(add_table(database, "test.void() :: VOID", 8, series_next) == CN_ERR_ARGUMENT);
    CN_CHECK(add_table(database, series, sizeof(struct series), series_next) == CN_ERR_ARGUMENT);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}

/* [n, {k: 'v'}, [..n items..]] through the result writer; n of -1 leaves the list open. */
static cn_status nest(cn_fn_ctx *ctx, const cn_value *args, uint32_t n, cn_value *out)
{
    (void)n, (void)out;
    cn_value_writer w;
    TRY(cn_fn_result_writer(ctx, &w));
    TRY(cn_value_writer_begin(w, CN_VE_LIST_BEGIN));
    TRY(cn_value_writer_scalar(w, &args[0]));
    if (args[0].u.i64 < 0) return CN_OK;
    TRY(cn_value_writer_begin(w, CN_VE_MAP_BEGIN));
    TRY(cn_value_writer_begin(w, CN_VE_MAP_KEY));
    TRY(cn_value_writer_bytes(w, "k", 1));
    TRY(cn_value_writer_end(w));
    const cn_value v = {.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)"v", 1}};
    TRY(cn_value_writer_scalar(w, &v));
    TRY(cn_value_writer_end(w));
    TRY(cn_value_writer_begin(w, CN_VE_LIST_BEGIN));
    for (int64_t i = 0; i < args[0].u.i64; i++) {
        cn_value item = {.type = CN_TYPE_INT64};
        item.u.i64 = i;
        TRY(cn_value_writer_scalar(w, &item));
    }
    TRY(cn_value_writer_end(w));
    TRY(cn_value_writer_end(w));
    return cn_value_writer_end(w);
}

/* A container result: small, large (100,000 items) and unfinished. */
CN_TEST(u_api_engine_host_result_writer)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    char out[512];
    scratch_path(path, sizeof path, "host_result_writer");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(add_function(database, "test.nest(n :: INTEGER) :: LIST OF ANY", nest, nullptr) == CN_OK);
    CN_CHECK(rows_text(conn, "WITH test.nest(2) AS l RETURN size(l) AS s, l[0] AS a, l[1].k AS k, l[2][1] AS b", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "3|2|v|1;") == 0);
    CN_CHECK(rows_text(conn, "WITH test.nest(100000) AS l RETURN size(l[2]) AS n, l[2][99999] AS last, l[1].k AS k",
                       out, sizeof out) == CN_OK &&
             strcmp(out, "100000|99999|v;") == 0);
    CN_CHECK(rows_text(conn, "RETURN test.nest(-1) AS l", out, sizeof out) == CN_ERR_MISUSE);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}
