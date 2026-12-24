/* Host registrations of every kind on the real engine: a scalar function that reads its list argument, a fixed-state
 * aggregate through a spilling grouping, collecting aggregates over a group larger than the memory limit and over
 * argument pairs, a table function and a table procedure. Also the refusals of cn_register_aggregate. */
#include "engine_test.h"

#include <stdint.h>

#define TRY(expr)                                                                                                      \
    do {                                                                                                               \
        const cn_status try_status = (expr);                                                                           \
        if (try_status != CN_OK) return try_status;                                                                    \
    } while (0)

enum : uint32_t { EVENT_CAP = 256, GROUP_N = 2000000, GROUP_G = 1000000 };

static cn_event events[EVENT_CAP];

static cn_status rows_of(cn_stmt stmt, char *out, size_t cap)
{
    cn_result result = {0};
    cn_batch batch;
    size_t used = 0;
    out[0] = 0;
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
    return status;
}

static cn_status rows_text(cn_conn conn, uint32_t lang, const char *text, char *out, size_t cap)
{
    cn_stmt stmt;
    TRY(cn_prepare(conn, lang, text, strlen(text), 0, &stmt, nullptr));
    cn_status status = rows_of(stmt, out, cap);
    cn_status closed = cn_stmt_close(stmt);
    return status != CN_OK ? status : closed;
}

static cn_status rows_digest(cn_conn conn, uint32_t lang, const char *text, uint64_t *rows, uint64_t *hash)
{
    cn_stmt stmt;
    cn_result result = {0};
    cn_batch batch;
    *rows = 0;
    *hash = 14695981039346656037ull;
    TRY(cn_prepare(conn, lang, text, strlen(text), 0, &stmt, nullptr));
    cn_status status = cn_execute(stmt, &result, nullptr);
    while (status == CN_OK && (status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
        uint32_t count = 0, cols = 0;
        status = cn_batch_rows(batch, &count);
        if (status == CN_OK) status = cn_result_column_count(result, &cols);
        for (uint32_t row = 0; row < count && status == CN_OK; row++) {
            for (uint32_t col = 0; col < cols && status == CN_OK; col++) {
                cn_value value;
                char piece[64];
                uint32_t got = 0;
                uint8_t done = 0;
                status = cn_batch_value(batch, col, row, &value);
                if (status == CN_OK) status = cn_value_text(&value, CN_TEXT_PLAIN, 0, piece, sizeof piece, &got, &done);
                for (uint32_t k = 0; status == CN_OK && k < got; k++)
                    *hash = (*hash ^ (uint8_t)piece[k]) * 1099511628211ull;
                const uint8_t sep = col + 1 < cols ? '|' : ';';
                *hash = (*hash ^ sep) * 1099511628211ull;
            }
            *rows += 1;
        }
        cn_status released = cn_batch_release(batch);
        if (status == CN_OK) status = released;
    }
    if (status == CN_EOF) status = CN_OK;
    if (result.v != 0) (void)cn_result_close(result);
    cn_status closed = cn_stmt_close(stmt);
    return status != CN_OK ? status : closed;
}

static cn_status run_error(cn_conn conn, const char *text, cn_error *err)
{
    cn_stmt stmt;
    cn_result result = {0};
    cn_batch batch;
    TRY(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr));
    cn_status status = cn_execute(stmt, &result, err);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, err)) == CN_OK) (void)cn_batch_release(batch);
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status == CN_EOF ? CN_OK : status;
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

static cn_status take_spills(cn_db database, uint32_t *spills)
{
    uint32_t n = 0;
    uint64_t lost = 0;
    *spills = 0;
    do {
        TRY(cn_events_read(database, events, EVENT_CAP, &n, &lost));
        if (lost != 0) return CN_ERR_INTERNAL;
        for (uint32_t i = 0; i < n; i++) *spills += events[i].kind == CN_EVENT_SPILL;
    } while (n == EVENT_CAP);
    return CN_OK;
}

static cn_status reg_function(cn_db database, const char *signature,
                              cn_status (*call)(cn_fn_ctx *, const cn_value *, uint32_t, cn_value *))
{
    const cn_function_def def = {.struct_size = sizeof def,
                                 .flags = CN_FN_DETERMINISTIC,
                                 .signature = signature,
                                 .signature_len = strlen(signature),
                                 .call = call};
    return cn_register_function(database, &def, nullptr);
}

typedef cn_status (*agg_step_fn)(cn_fn_ctx *, void *, const cn_value *, uint32_t);
typedef cn_status (*agg_merge_fn)(cn_fn_ctx *, void *, const void *);
typedef cn_status (*agg_finalize_fn)(cn_fn_ctx *, void *, cn_value *);

static cn_status reg_aggregate(cn_db database, const char *signature, uint32_t flags, uint32_t state_size,
                               agg_step_fn step, agg_merge_fn merge, agg_finalize_fn finalize, cn_error *err)
{
    const cn_aggregate_def def = {.struct_size = sizeof def,
                                  .flags = flags,
                                  .signature = signature,
                                  .signature_len = strlen(signature),
                                  .state_size = state_size,
                                  .step = step,
                                  .merge = merge,
                                  .finalize = finalize};
    return cn_register_aggregate(database, &def, err);
}

static int64_t load_i64(const unsigned char *p)
{
    int64_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static void store_i64(unsigned char *p, int64_t v)
{
    memcpy(p, &v, sizeof v);
}

struct fsum_state {
    unsigned char bytes[64];
};

static cn_status fsum_step(cn_fn_ctx *fn, void *state, const cn_value *args, uint32_t n)
{
    (void)fn, (void)n;
    if (args[0].type == CN_TYPE_NULL) return CN_OK;
    unsigned char *s = state;
    store_i64(s, load_i64(s) + args[0].u.i64);
    store_i64(s + 8, load_i64(s + 8) + 1);
    return CN_OK;
}

static cn_status fsum_merge(cn_fn_ctx *fn, void *state, const void *other)
{
    (void)fn;
    unsigned char *s = state;
    const unsigned char *o = other;
    store_i64(s, load_i64(s) + load_i64(o));
    store_i64(s + 8, load_i64(s + 8) + load_i64(o + 8));
    return CN_OK;
}

static cn_status fsum_finalize(cn_fn_ctx *fn, void *state, cn_value *out)
{
    (void)fn;
    *out = (cn_value){.type = CN_TYPE_INT64};
    out->u.i64 = load_i64(state);
    return CN_OK;
}

static cn_status zero_finalize(cn_fn_ctx *fn, void *state, cn_value *out)
{
    (void)fn, (void)state;
    *out = (cn_value){.type = CN_TYPE_INT64};
    return CN_OK;
}

static cn_status nop_merge(cn_fn_ctx *fn, void *state, const void *other)
{
    (void)fn, (void)state, (void)other;
    return CN_OK;
}

static cn_status cnt_finalize(cn_fn_ctx *fn, void *state, cn_value *out)
{
    (void)state;
    cn_value_reader reader;
    TRY(cn_fn_arg_reader(fn, 0, &reader));
    cn_value_event event = 0;
    cn_value scalar = {.type = CN_TYPE_NULL};
    cn_status status = CN_OK;
    uint64_t items = 0, bytes = 0;
    uint32_t depth = 0;
    while ((status = cn_value_reader_next(reader, &event, &scalar, nullptr)) == CN_OK && event != CN_VE_END) {
        if (event == CN_VE_LIST_BEGIN) {
            depth++;
        } else if (event == CN_VE_LIST_END) {
            depth--;
        } else if (depth == 1 && (event == CN_VE_SCALAR || event == CN_VE_LARGE_SCALAR)) {
            items++;
            if (scalar.type == CN_TYPE_STRING) bytes += scalar.u.bytes.len;
        }
    }
    (void)cn_value_reader_close(reader);
    if (status != CN_OK) return status;
    *out = (cn_value){.type = CN_TYPE_INT64};
    out->u.i64 = (int64_t)(items * 1000000ull + bytes % 1000000ull);
    return CN_OK;
}

static cn_status pairs_finalize(cn_fn_ctx *fn, void *state, cn_value *out)
{
    (void)state;
    cn_value_reader reader;
    TRY(cn_fn_arg_reader(fn, 0, &reader));
    cn_value_event event = 0;
    cn_value scalar = {.type = CN_TYPE_NULL};
    cn_status status = CN_OK;
    uint32_t depth = 0, width = 0;
    int64_t vals[2] = {0, 0}, sum = 0;
    bool bad = false;
    while ((status = cn_value_reader_next(reader, &event, &scalar, nullptr)) == CN_OK && event != CN_VE_END) {
        if (event == CN_VE_LIST_BEGIN) {
            depth++;
            if (depth == 2) width = 0;
        } else if (event == CN_VE_LIST_END) {
            if (depth == 2) {
                if (width != 2)
                    bad = true;
                else
                    sum += vals[0] * vals[1];
            }
            depth--;
        } else if (depth == 2 && event == CN_VE_SCALAR) {
            if (scalar.type != CN_TYPE_INT64 || width >= 2)
                bad = true;
            else
                vals[width] = scalar.u.i64;
            width++;
        } else {
            bad = true;
        }
    }
    (void)cn_value_reader_close(reader);
    if (status != CN_OK) return status;
    if (bad) return cn_fn_error(fn, CN_ERR_ARGUMENT, "a pair is not a list of two integers", 35);
    *out = (cn_value){.type = CN_TYPE_INT64};
    out->u.i64 = sum;
    return CN_OK;
}

static cn_status len_call(cn_fn_ctx *fn, const cn_value *args, uint32_t n, cn_value *out)
{
    (void)n;
    if (args[0].type == CN_TYPE_NULL) {
        *out = (cn_value){.type = CN_TYPE_NULL};
        return CN_OK;
    }
    cn_value_reader reader;
    TRY(cn_fn_arg_reader(fn, 0, &reader));
    cn_value_event event = 0;
    cn_value scalar = {.type = CN_TYPE_NULL};
    cn_status status = CN_OK;
    uint32_t depth = 0;
    int64_t items = 0;
    while ((status = cn_value_reader_next(reader, &event, &scalar, nullptr)) == CN_OK && event != CN_VE_END) {
        if (event == CN_VE_LIST_END || event == CN_VE_MAP_END || event == CN_VE_PATH_END) {
            depth--;
            continue;
        }
        if (depth == 1) items++;
        if (event == CN_VE_LIST_BEGIN || event == CN_VE_MAP_BEGIN || event == CN_VE_PATH_BEGIN) depth++;
    }
    (void)cn_value_reader_close(reader);
    if (status != CN_OK) return status;
    *out = (cn_value){.type = CN_TYPE_INT64};
    out->u.i64 = items;
    return CN_OK;
}

static cn_status inc_call(cn_fn_ctx *fn, const cn_value *args, uint32_t n, cn_value *out)
{
    (void)fn, (void)n;
    *out = args[0];
    if (args[0].type == CN_TYPE_INT64) out->u.i64++;
    return CN_OK;
}

struct gen_state {
    int64_t n, next;
};

static cn_status gen_open(cn_fn_ctx *ctx, void *state, const cn_value *args, uint32_t n)
{
    struct gen_state *g = state;
    (void)ctx;
    if (n != 1 || args[0].type != CN_TYPE_INT64) return CN_ERR_ARGUMENT;
    g->n = args[0].u.i64;
    return CN_OK;
}

static cn_status gen_next(cn_fn_ctx *ctx, void *state, uint32_t *done)
{
    struct gen_state *g = state;
    for (; g->next < g->n; g->next++) {
        const cn_value cell = int_cell(g->next);
        cn_status status = cn_fn_row(ctx, &cell, 1);
        if (status == CN_EOF) return CN_OK;
        if (status != CN_OK) return status;
    }
    *done = 1;
    return CN_OK;
}

static void gen_close(void *state)
{
    (void)state;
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

CN_TEST(u_api_register_property)
{
    cn_db database;
    cn_conn conn;
    char out[64];
    CN_CHECK(cn_open(nullptr, 0, nullptr, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:O {k: 7})-[:R {w: 3}]->(:O)") == CN_OK);
    const char *queries[] = {"g.V().properties('k')", "g.E().properties('w')"};
    const char *signatures[] = {"ns.vertex() :: (p :: ANY)", "ns.edge() :: (p :: ANY)"};
    for (uint32_t i = 0; i < 2; i++) {
        cn_stmt stmt;
        cn_result result;
        cn_batch batch;
        cn_value property;
        CN_CHECK(cn_prepare(conn, CN_LANG_GREMLIN, queries[i], strlen(queries[i]), 0, &stmt, nullptr) == CN_OK);
        CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
        CN_CHECK(cn_batch_value(batch, 0, 0, &property) == CN_OK);
        CN_CHECK(property.type == CN_TYPE_PROPERTY);
        cn_value truncated = property;
        truncated.u.bytes.len--;
        CN_CHECK(add_procedure(database, signatures[i], &truncated, 1, nullptr) == CN_ERR_ARGUMENT);
        CN_CHECK(add_procedure(database, signatures[i], &property, 1, nullptr) == CN_OK);
        CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    }
    CN_CHECK(rows_text(conn, CN_LANG_GREMLIN, "g.call('ns.vertex').key()", out, sizeof out) == CN_OK &&
             strcmp(out, "k;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_GREMLIN, "g.call('ns.vertex').element().values('k')", out, sizeof out) == CN_OK &&
             strcmp(out, "7;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_GREMLIN, "g.call('ns.edge').value()", out, sizeof out) == CN_OK &&
             strcmp(out, "3;") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
}

static char pad_text[901];

/* ns.len, ns.fsum (spilling), ns.cnt (a 45 MB group), ns.pairs, ns.gen and ns.city from openCypher. ns.inc also from
 * SPARQL. */
CN_TEST(u_api_register)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    char out[512];
    char text[256];
    char want[64];
    cn_error err;
    scratch_path(path, sizeof path, "register");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 32ull << 20,
                               .threads = 2};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);

    CN_CHECK(reg_function(database, "ns.len(xs :: LIST OF ANY?) :: INTEGER?", len_call) == CN_OK);
    CN_CHECK(reg_function(database, "ns.inc(x :: INTEGER?) :: INTEGER?", inc_call) == CN_OK);
    CN_CHECK(reg_aggregate(database, "ns.fsum(x :: INTEGER?) :: INTEGER?", CN_FN_DETERMINISTIC,
                           sizeof(struct fsum_state), fsum_step, fsum_merge, fsum_finalize, &err) == CN_OK);
    CN_CHECK(reg_aggregate(database, "ns.cnt(x :: STRING?) :: INTEGER?", CN_AGG_COLLECTING, 0, nullptr, nullptr,
                           cnt_finalize, &err) == CN_OK);
    CN_CHECK(reg_aggregate(database, "ns.pairs(a :: INTEGER?, b :: INTEGER?) :: INTEGER?", CN_AGG_COLLECTING, 0,
                           nullptr, nullptr, pairs_finalize, &err) == CN_OK);
    const char *gen_signature = "ns.gen(n :: INTEGER) :: (i :: INTEGER)";
    const cn_table_function_def gen = {.struct_size = sizeof gen,
                                       .signature = gen_signature,
                                       .signature_len = strlen(gen_signature),
                                       .state_size = sizeof(struct gen_state),
                                       .open = gen_open,
                                       .next = gen_next,
                                       .close = gen_close};
    CN_CHECK(cn_register_table_function(database, &gen, &err) == CN_OK);
    const cn_value cities[] = {text_cell("Andres"), int_cell(1), text_cell("Malmo"),  int_cell(46),
                               text_cell("Stefan"), int_cell(1), text_cell("Berlin"), int_cell(49),
                               text_cell("Stefan"), int_cell(2), text_cell("Munich"), int_cell(49),
                               text_cell("Petra"),  int_cell(1), text_cell("London"), int_cell(44)};
    CN_CHECK(add_procedure(database,
                           "ns.city(name :: STRING?, id :: INTEGER?) :: (city :: STRING?, country_code :: INTEGER?)",
                           cities, 4, &err) == CN_OK);

    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER, "RETURN ns.len([1, 2, 3]) AS n", out, sizeof out) == CN_OK &&
             strcmp(out, "3;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER, "RETURN ns.len([]) AS e, ns.len([[1, 2], 3]) AS m", out, sizeof out) ==
                 CN_OK &&
             strcmp(out, "0|2;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER, "RETURN ns.inc(41) AS v", out, sizeof out) == CN_OK &&
             strcmp(out, "42;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_SPARQL, "SELECT ?v WHERE { BIND(<ns.inc>(41) AS ?v) }", out, sizeof out) ==
                 CN_OK &&
             strcmp(out, "42;") == 0);

    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER, "UNWIND [1, null, 2] AS i RETURN ns.fsum(i) AS s", out, sizeof out) ==
                 CN_OK &&
             strcmp(out, "3;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER, "UNWIND [] AS i RETURN ns.fsum(i) AS s", out, sizeof out) == CN_OK &&
             strcmp(out, "0;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER,
                       "UNWIND range(1, 10) AS i RETURN i % 3 AS g, ns.fsum(i) AS s ORDER BY g", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "0|18;1|22;2|15;") == 0);

    uint32_t spills = 0;
    CN_CHECK(take_spills(database, &spills) == CN_OK);
    snprintf(text, sizeof text, "UNWIND range(1, %u) AS i RETURN i %% %u AS g, ns.fsum(i) AS s ORDER BY g", GROUP_N,
             GROUP_G);
    uint64_t rows_fsum = 0, hash_fsum = 0;
    CN_CHECK(rows_digest(conn, CN_LANG_OPENCYPHER, text, &rows_fsum, &hash_fsum) == CN_OK);
    CN_CHECK(take_spills(database, &spills) == CN_OK && spills > 0);
    snprintf(text, sizeof text, "UNWIND range(1, %u) AS i RETURN i %% %u AS g, sum(i) AS s ORDER BY g", GROUP_N,
             GROUP_G);
    uint64_t rows_sum = 0, hash_sum = 0;
    CN_CHECK(rows_digest(conn, CN_LANG_OPENCYPHER, text, &rows_sum, &hash_sum) == CN_OK);
    CN_CHECK(rows_fsum == GROUP_G && rows_sum == rows_fsum && hash_sum == hash_fsum);

    memset(pad_text, 'p', 900);
    pad_text[900] = 0;
    uint64_t bytes = 0;
    for (int i = 1; i <= 50000; i++) {
        char digits[16];
        snprintf(digits, sizeof digits, "%d", i);
        bytes += 900 + (uint64_t)strlen(digits);
    }
    snprintf(want, sizeof want, "%llu;", (unsigned long long)(50001ull * 1000000ull + bytes % 1000000ull));
    cn_stmt stmt;
    const char *cnt_text =
        "UNWIND (range(1, 50000) + [null]) AS i RETURN ns.cnt(CASE WHEN i IS NULL THEN null ELSE $pad "
        "+ toString(i) END) AS c";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, cnt_text, strlen(cnt_text), 0, &stmt, nullptr) == CN_OK);
    const cn_value pad = text_cell(pad_text);
    CN_CHECK(cn_bind_value(stmt, "pad", 3, &pad) == CN_OK);
    CN_CHECK(rows_of(stmt, out, sizeof out) == CN_OK && strcmp(out, want) == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);

    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER, "UNWIND range(1, 10) AS i RETURN ns.pairs(i, i + 1) AS p", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "440;") == 0);

    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER, "CALL ns.gen(3) YIELD i RETURN i", out, sizeof out) == CN_OK &&
             strcmp(out, "0;1;2;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER, "UNWIND [2, 1] AS k CALL ns.gen(k) YIELD i RETURN k, i", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "2|0;2|1;1|0;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER,
                       "CALL ns.city('Stefan', 1) YIELD city, country_code RETURN city, country_code", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "Berlin|49;") == 0);

    // GQL calls the same registrations.
    CN_CHECK(rows_text(conn, CN_LANG_GQL, "RETURN ns.len([1, 2, 3]) AS n", out, sizeof out) == CN_OK &&
             strcmp(out, "3;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_GQL, "FOR i IN [1, null, 2] RETURN ns.fsum(i) AS s", out, sizeof out) == CN_OK &&
             strcmp(out, "3;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_GQL, "FOR i IN [1, 2, 3] RETURN ns.pairs(i, i) AS p", out, sizeof out) == CN_OK &&
             strcmp(out, "14;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_GQL, "CALL ns.gen(2) YIELD i RETURN i", out, sizeof out) == CN_OK &&
             strcmp(out, "0;1;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_GQL, "CALL ns.city('Petra', 1) YIELD city RETURN city", out, sizeof out) ==
                 CN_OK &&
             strcmp(out, "London;") == 0);

    // SPARQL calls a host aggregate by its IRI: grouped, with DISTINCT, and with two arguments.
    CN_CHECK(rows_text(conn, CN_LANG_SPARQL, "SELECT (<ns.fsum>(?i) AS ?s) WHERE { VALUES ?i { 1 2 } }", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "3;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_SPARQL,
                       "SELECT ?g (<ns.fsum>(?i) AS ?s) WHERE { VALUES (?g ?i) { (1 1) (1 2) (2 5) } } GROUP BY ?g "
                       "ORDER BY ?g",
                       out, sizeof out) == CN_OK &&
             strcmp(out, "1|3;2|5;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_SPARQL, "SELECT (<ns.fsum>(DISTINCT ?i) AS ?s) WHERE { VALUES ?i { 1 1 2 } }", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "3;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_SPARQL, "SELECT (<ns.pairs>(?i, ?i) AS ?p) WHERE { VALUES ?i { 1 2 3 } }", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "14;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_SPARQL,
                       "PREFIX ns: <ns.> SELECT ?g (ns:fsum(?i) AS ?s) WHERE { VALUES (?g ?i) { (1 1) (1 2) } } "
                       "GROUP BY ?g",
                       out, sizeof out) == CN_OK &&
             strcmp(out, "1|3;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_SPARQL, "SELECT ?i WHERE { VALUES ?i { 1 } FILTER(<ns.fsum>(?i) > 0) }", out,
                       sizeof out) == CN_ERR_SEMANTIC);

    // Gremlin reaches host procedures and table functions through call().
    CN_CHECK(rows_text(conn, CN_LANG_GREMLIN, "g.call('ns.gen').with('n', 2)", out, sizeof out) == CN_OK &&
             strcmp(out, "0;1;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_GREMLIN, "g.call('ns.city').with('name', 'Petra').with('id', 1).select('city')",
                       out, sizeof out) == CN_OK &&
             strcmp(out, "London;") == 0);

    // A procedure yields a node and a relationship that a batch lent, which are elements of the current graph.
    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER, "CREATE (:O {k: 7})-[:R {w: 3}]->(:O {k: 8})", out, sizeof out) ==
             CN_OK);
    const char *pair_text = "MATCH (a:O {k: 7})-[r:R]->() RETURN a, r";
    cn_stmt pair_stmt;
    cn_result pair_result = {0};
    cn_batch pair_batch;
    cn_value owners[4] = {text_cell("a"), {0}, text_cell("r"), {0}};
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, pair_text, strlen(pair_text), 0, &pair_stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(pair_stmt, &pair_result, nullptr) == CN_OK &&
             cn_result_next(pair_result, &pair_batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(pair_batch, 0, 0, &owners[1]) == CN_OK &&
             cn_batch_value(pair_batch, 1, 0, &owners[3]) == CN_OK);
    CN_CHECK(cn_batch_release(pair_batch) == CN_OK && cn_result_close(pair_result) == CN_OK &&
             cn_stmt_close(pair_stmt) == CN_OK);
    CN_CHECK(add_procedure(database, "ns.owner(key :: STRING?) :: (element :: ANY)", owners, 2, &err) == CN_OK);
    CN_CHECK(rows_text(conn, CN_LANG_OPENCYPHER, "CALL ns.owner('a') YIELD element RETURN element.k", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "7;") == 0);
    CN_CHECK(rows_text(conn, CN_LANG_GREMLIN, "g.call('ns.owner').with('key', 'r').element().values('w')", out,
                       sizeof out) == CN_OK &&
             strcmp(out, "3;") == 0);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

static cn_status probe_append = CN_OK, probe_writer = CN_OK;

static cn_status probe_step(cn_fn_ctx *fn, void *state, const cn_value *args, uint32_t n)
{
    (void)state, (void)args;
    cn_value_writer writer = {0};
    uint32_t got = 0;
    cn_value_reader reader;
    if (cn_fn_arg_read(fn, 0, 0, nullptr, 0, &got) != CN_ERR_TYPE ||
        cn_fn_arg_read(fn, n, 0, nullptr, 0, &got) != CN_ERR_ARGUMENT ||
        cn_fn_arg_reader(fn, n, &reader) != CN_ERR_ARGUMENT || cn_fn_row(fn, nullptr, 0) != CN_ERR_MISUSE ||
        cn_fn_error(fn, CN_OK, nullptr, 0) != CN_ERR_ARGUMENT)
        return CN_ERR_INTERNAL;
    probe_append = cn_fn_result_append(fn, "x", 1);
    probe_writer = cn_fn_result_writer(fn, &writer);
    return CN_OK;
}

static cn_status invalid_result(cn_fn_ctx *fn, const cn_value *args, uint32_t n, cn_value *out)
{
    (void)fn, (void)n;
    if (args[0].u.i64 == 0) return CN_EOF;
    *out = (cn_value){.type = CN_TYPE_RDF_TERM};
    out->u.term.kind = CN_RDF_LITERAL;
    out->u.term.direction = CN_RDF_DIR_LTR;
    return CN_OK;
}

static cn_status boom_step(cn_fn_ctx *fn, void *state, const cn_value *args, uint32_t n)
{
    (void)state, (void)args, (void)n;
    return cn_fn_error(fn, CN_ERR_ARGUMENT, "bad", 3);
}

/* Each refused registration returns CN_ERR_ARGUMENT. A step's misuse and a step error reach the statement. */
CN_TEST(u_api_register_refusals)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error err;
    scratch_path(path, sizeof path, "register_refusals");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);

    CN_CHECK(reg_function(database, "ns.invalid(x :: INTEGER) :: ANY?", invalid_result) == CN_OK);
    CN_CHECK(run_error(conn, "RETURN ns.invalid(0) AS v", &err) == CN_ERR_MISUSE);
    CN_CHECK(run_error(conn, "RETURN ns.invalid(1) AS v", &err) == CN_ERR_UNSUPPORTED);
    CN_CHECK(cn_register_function(database, nullptr, &err) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_register_table_function(database, nullptr, &err) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_register_table_procedure(database, nullptr, &err) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_register_aggregate(database, nullptr, &err) == CN_ERR_ARGUMENT);
    CN_CHECK(reg_aggregate(database, "ns.r1(x :: INTEGER?) :: INTEGER?", CN_AGG_COLLECTING, 8, nullptr, nullptr,
                           zero_finalize, &err) == CN_ERR_ARGUMENT);
    CN_CHECK(reg_aggregate(database, "ns.r2(x :: INTEGER?) :: INTEGER?", CN_FN_DETERMINISTIC, 0, probe_step, nop_merge,
                           zero_finalize, &err) == CN_ERR_ARGUMENT);
    CN_CHECK(reg_aggregate(database, "ns.r3(x :: INTEGER?) :: INTEGER?", 0, 4097, probe_step, nop_merge, zero_finalize,
                           &err) == CN_ERR_ARGUMENT);
    CN_CHECK(reg_aggregate(database, "ns.r4(x :: INTEGER?) :: INTEGER?", 0, 8, probe_step, nullptr, zero_finalize,
                           &err) == CN_ERR_ARGUMENT);
    CN_CHECK(reg_aggregate(database, "ns.r5(x :: INTEGER?) :: INTEGER?", 0, 8, probe_step, nop_merge, nullptr, &err) ==
             CN_ERR_ARGUMENT);
    CN_CHECK(reg_aggregate(database, "ns.r6(x :: INTEGER?) :: INTEGER?", 4, 8, probe_step, nop_merge, zero_finalize,
                           &err) == CN_ERR_ARGUMENT);
    CN_CHECK(reg_aggregate(database, "ns.r7(x :: INTEGER?)", 0, 8, probe_step, nop_merge, zero_finalize, &err) ==
             CN_ERR_SYNTAX);
    CN_CHECK(reg_aggregate(database, "ns.r8(x :: INTEGER?) :: VOID", 0, 8, probe_step, nop_merge, zero_finalize,
                           &err) == CN_ERR_ARGUMENT);

    CN_CHECK(reg_aggregate(database, "ns.probe(x :: INTEGER?) :: INTEGER?", 0, 8, probe_step, nop_merge, zero_finalize,
                           &err) == CN_OK);
    CN_CHECK(reg_aggregate(database, "ns.probe(x :: INTEGER?) :: INTEGER?", 0, 8, probe_step, nop_merge, zero_finalize,
                           &err) == CN_ERR_ARGUMENT);
    CN_CHECK(reg_aggregate(database, "ns.boom(x :: INTEGER?) :: INTEGER?", 0, 8, boom_step, nop_merge, zero_finalize,
                           &err) == CN_OK);

    CN_CHECK(run_error(conn, "UNWIND [1] AS i RETURN ns.probe(i) AS p", &err) == CN_OK);
    CN_CHECK(probe_append == CN_ERR_MISUSE && probe_writer == CN_ERR_MISUSE);

    CN_CHECK(run_error(conn, "UNWIND [1] AS i RETURN ns.boom(i) AS b", &err) == CN_ERR_ARGUMENT);
    CN_CHECK(strcmp(cn_error_message(&err), "bad") == 0);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}
