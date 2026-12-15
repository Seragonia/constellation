/* SPARQL's functions that need a dictionary id: STRDT and STRLANG literals, xsd:float literals, derived integer
 * literals, integers past int64, TIMEZONE's duration literal. Each case is a plan of Values, Project and Result over
 * the test store, and its value renders as text: 'text', <iri>, "lexical"@tag, "lexical"^^<datatype>, a number, or
 * error for unbound. */
#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

#define XSD "http://www.w3.org/2001/XMLSchema#"

enum : uint32_t { INT_TAGS = 1u << FMT_TAG_INTEGER, RESULT_CAP = 1024 };

static struct exec_test fixture;
static uint8_t fake_txn;

struct text_sink {
    struct val_sink base;
    char *buf;
    size_t len, cap;
};

static cn_status text_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct text_sink *text = (struct text_sink *)(void *)sink;
    if (n > text->cap - text->len) return CN_ERR_UNSUPPORTED;
    memcpy(text->buf + text->len, bytes, n);
    text->len += n;
    return CN_OK;
}

/* The datatype IRI of an RDF literal's datatype id, rendered as <iri>. */
static cn_status datatype_text(uint64_t id, struct text_sink *out)
{
    struct exec_test_sink iri = {{exec_test_sink_write}, {0}, 0};
    CN_TRY(store_term_get(fixture.ctx.txn, 0, id, &iri.base));
    base_cursor cur = {iri.buf, iri.buf + iri.len};
    val_ref value;
    if (!val_decode(&cur, &value)) return CN_ERR_INTERNAL;
    CN_TRY(text_write(&out->base, (const uint8_t *)"<", 1));
    CN_TRY(text_write(&out->base, value.u.s.ptr, (uint32_t)value.u.s.len));
    return text_write(&out->base, (const uint8_t *)">", 1);
}

static cn_status render(const val_ref *value, struct text_sink *out)
{
    char scratch[256];
    switch (value->tag) {
    case FMT_TAG_UNBOUND: return text_write(&out->base, (const uint8_t *)"error", 5);
    case FMT_TAG_NULL: return text_write(&out->base, (const uint8_t *)"null", 4);
    case FMT_TAG_TRUE: return text_write(&out->base, (const uint8_t *)"true", 4);
    case FMT_TAG_FALSE: return text_write(&out->base, (const uint8_t *)"false", 5);
    case FMT_TAG_INTEGER: {
        int n = snprintf(scratch, sizeof scratch, "%lld", (long long)value->u.i);
        return text_write(&out->base, (const uint8_t *)scratch, (uint32_t)n);
    }
    case FMT_TAG_STRING:
        CN_TRY(text_write(&out->base, (const uint8_t *)"'", 1));
        CN_TRY(text_write(&out->base, value->u.s.ptr, (uint32_t)value->u.s.len));
        return text_write(&out->base, (const uint8_t *)"'", 1);
    case FMT_TAG_BLANK_NODE: {
        int n = snprintf(scratch, sizeof scratch, "_:b%llu", (unsigned long long)(uint64_t)value->u.i);
        return text_write(&out->base, (const uint8_t *)scratch, (uint32_t)n);
    }
    case FMT_TAG_IRI:
        CN_TRY(text_write(&out->base, (const uint8_t *)"<", 1));
        CN_TRY(text_write(&out->base, value->u.s.ptr, (uint32_t)value->u.s.len));
        return text_write(&out->base, (const uint8_t *)">", 1);
    case FMT_TAG_RDF_LITERAL: {
        base_cursor cur = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
        uint64_t lex_len = 0, lang_len = 0, id = 0;
        if (!base_rd_leb128(&cur, &lex_len)) return CN_ERR_CORRUPT_TEMP;
        const uint8_t *lex = cur.p;
        cur.p += lex_len;
        if (!base_rd_u64le(&cur, &id) || !base_rd_leb128(&cur, &lang_len)) return CN_ERR_CORRUPT_TEMP;
        const uint8_t *lang = cur.p;
        CN_TRY(text_write(&out->base, (const uint8_t *)"\"", 1));
        CN_TRY(text_write(&out->base, lex, (uint32_t)lex_len));
        CN_TRY(text_write(&out->base, (const uint8_t *)"\"", 1));
        if (lang_len > 0) {
            CN_TRY(text_write(&out->base, (const uint8_t *)"@", 1));
            return text_write(&out->base, lang, (uint32_t)lang_len);
        }
        CN_TRY(text_write(&out->base, (const uint8_t *)"^^", 2));
        return datatype_text(id, out);
    }
    default: {
        struct val_sink *sink = &out->base;
        return val_text(value, VAL_TEXT_PLAIN, sink);
    }
    }
}

static plan_ref constant(const val_ref *value)
{
    return exec_test_const(&fixture, value);
}

static plan_ref str(const char *text)
{
    return exec_test_str(&fixture, text);
}

static plan_ref iri(const char *text)
{
    return constant(&(val_ref){.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)text, strlen(text)}});
}

static plan_ref xsd(const char *local)
{
    char text[96];
    (void)snprintf(text, sizeof text, XSD "%s", local);
    return iri(text);
}

/* A call of the SPARQL function name on n argument expressions. */
static plan_ref call(const char *name, uint32_t n, const plan_ref *args)
{
    const struct func_entry *entry = nullptr;
    cn_slice key = {(const uint8_t *)name, strlen(name)};
    if (exec_func_find(fixture.ctx.funcs, 5, key, n, &entry) != CN_OK || entry == nullptr) return 0;
    struct plan_expr e = {.kind = PLAN_EXPR_CALL, .arg = exec_func_id(fixture.ctx.funcs, entry), .child_count = n};
    for (uint32_t i = 0; i < n; i++)
        if (plan_list_append(&fixture.arena, &e.children, args[i]) != CN_OK) return 0;
    return exec_test_object(&fixture, &e, sizeof e);
}

static plan_ref call1(const char *name, plan_ref a)
{
    return call(name, 1, (plan_ref[]){a});
}

static plan_ref call2(const char *name, plan_ref a, plan_ref b)
{
    return call(name, 2, (plan_ref[]){a, b});
}

/* Runs the exprs as the cells of one row of a Values, Project and Result plan; the values are rendered into out, cells
 * by ','. */
static cn_status eval_cells(const plan_ref *exprs, uint32_t n, char *out, size_t cap)
{
    const uint32_t tags = PLAN_TYPE_ANY_TAGS;
    const plan_ref cell = exec_test_int(&fixture, 0);
    const uint32_t tag_list[2] = {tags, tags};
    for (uint32_t i = 0; i < n; i++)
        if (exprs[i] == 0) return CN_ERR_INTERNAL;
    plan_ref root = exec_test_values(&fixture, 1, 1, &cell, (const uint32_t[]){INT_TAGS});
    struct plan_project project = {.items = exec_test_list(&fixture, n, exprs)};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, n, tag_list);
    root = exec_test_result(&fixture, root, n, tag_list);
    if (root == 0) return CN_ERR_INTERNAL;
    struct text_sink text = {{text_write}, out, 0, cap - 1};
    out[0] = 0;
    struct exec_stmt stmt;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, 40);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        for (uint32_t col = 0; col < n && status == CN_OK; col++) {
            uint8_t buf[FMT_INLINE_VALUE_MAX];
            val_ref value;
            status = exec_cell_read(&fixture.ctx, slab.ptr, col, 0, buf, &value);
            if (status == CN_OK && col > 0) status = text_write(&text.base, (const uint8_t *)",", 1);
            if (status == CN_OK) status = render(&value, &text);
        }
        exec_batch_unref(fixture.ctx.lobs, slab.ptr);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    }
    exec_stmt_close(&stmt);
    out[text.len] = 0;
    return status == CN_OK ? CN_OK : status == CN_EOF ? CN_OK : status;
}

/* Runs expr as the one cell of a Values, Project and Result plan; its value is rendered into out. */
static cn_status eval(plan_ref expr, char *out, size_t cap)
{
    return eval_cells(&expr, 1, out, cap);
}

static bool gives(plan_ref expr, const char *want)
{
    static char text[RESULT_CAP];
    cn_status status = eval(expr, text, sizeof text);
    if (status == CN_OK && strcmp(text, want) == 0) return true;
    printf("  %s: status %u, want %s\n", text, status, want);
    return false;
}

/* Two expressions evaluated in order in one statement: their values, cells by ','. */
static bool gives2(plan_ref first, plan_ref second, const char *want)
{
    static char text[RESULT_CAP];
    const plan_ref exprs[2] = {first, second};
    cn_status status = eval_cells(exprs, 2, text, sizeof text);
    if (status == CN_OK && strcmp(text, want) == 0) return true;
    printf("  %s: status %u, want %s\n", text, status, want);
    return false;
}

static bool fails(plan_ref expr)
{
    return gives(expr, "error");
}

/* A 3,000-byte string, built by the host function BIGSTR. */
static cn_status big_string(struct exec_ctx *ctx, const val_ref *, uint32_t, val_ref *out)
{
    struct fn_out result;
    uint8_t chunk[100];
    cn_status status = CN_OK;
    memset(chunk, 'a', sizeof chunk);
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    for (uint32_t i = 0; i < 30 && status == CN_OK; i++) status = fn_out_add(&result, chunk, sizeof chunk);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* SUMOF(args...): the SPARQL SUM over the arguments, run from the registry's SUM state inside the evaluation. */
static cn_status sum_of(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    const struct func_entry *entry = nullptr;
    cn_slice key = {(const uint8_t *)"SUM", 3};
    CN_TRY(exec_func_find(ctx->funcs, 5, key, 1, &entry));
    const struct exec_agg_vtab *vtab = entry->impl;
    static _Alignas(16) uint8_t state[4096];
    vtab->init(ctx, state);
    for (uint32_t i = 0; i < n; i++) CN_TRY(vtab->step(ctx, state, &args[i], 1));
    return vtab->finalize(ctx, state, out);
}

static void register_host(const char *name, exec_func_fn *fn, uint16_t lo, uint16_t hi)
{
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    const struct func_entry row = {.name = name,
                                   // NOLINTNEXTLINE(performance-no-int-to-ptr): the test registers into its own table
                                   .impl = (const void *)(uintptr_t)fn,
                                   .name_len = (uint32_t)strlen(name),
                                   .langs = 1u << 5,
                                   .argc_min = lo,
                                   .argc_max = hi,
                                   .kind = FUNC_SCALAR};
    CN_ASSERT(exec_func_register(funcs, &row) == CN_OK);
}

static void literals_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    sd_reset();
    register_host("BIGSTR", big_string, 0, 0);
    register_host("SUMOF", sum_of, 1, 4);
    CN_CHECK(gives(call2("STRDT", str("42"), xsd("integer")), "42"));
    CN_CHECK(gives(call2("STRDT", str("042"), xsd("integer")), "\"042\"^^<" XSD "integer>"));
    CN_CHECK(gives(call2("STRDT", str("abc"), xsd("integer")), "\"abc\"^^<" XSD "integer>"));
    CN_CHECK(
        gives(call2("STRDT", str("9223372036854775808"), xsd("integer")), "\"9223372036854775808\"^^<" XSD "integer>"));
    CN_CHECK(fails(call2("STRDT", str("300"), xsd("byte"))) && fails(call2("STRDT", str("-5"), xsd("unsignedInt"))));
    CN_CHECK(gives(call2("STRDT", str("200"), xsd("unsignedByte")), "\"200\"^^<" XSD "unsignedByte>"));
    CN_CHECK(gives(call2("STRDT", str("9223372036854775807"), xsd("unsignedLong")),
                   "\"9223372036854775807\"^^<" XSD "unsignedLong>"));
    CN_CHECK(gives(call2("STRDT", str("9223372036854775808"), xsd("unsignedLong")),
                   "\"9223372036854775808\"^^<" XSD "unsignedLong>"));
    CN_CHECK(gives(call2("STRDT", str("18446744073709551615"), xsd("unsignedLong")),
                   "\"18446744073709551615\"^^<" XSD "unsignedLong>"));
    CN_CHECK(fails(call2("STRDT", str("18446744073709551616"), xsd("unsignedLong"))));
    CN_CHECK(gives(call1(XSD "integer", call2("STRDT", str("9223372036854775808"), xsd("unsignedLong"))),
                   "\"9223372036854775808\"^^<" XSD "integer>"));
    CN_CHECK(gives(call2("STRDT", str("true"), xsd("boolean")), "true"));
    CN_CHECK(gives(call2("STRDT", str("1.50"), xsd("decimal")), "1.50"));
    CN_CHECK(gives(call2("STRDT", str("2011-01-10"), xsd("date")), "2011-01-10"));
    CN_CHECK(gives(call2("STRDT", str("x"), xsd("string")), "'x'"));
    const char *dt = "http://example.org/dt";
    CN_CHECK(gives(call2("STRDT", str("x"), iri(dt)), "\"x\"^^<http://example.org/dt>"));
    CN_CHECK(gives(call1("DATATYPE", call2("STRDT", str("x"), iri(dt))), "<http://example.org/dt>"));
    CN_CHECK(fails(call2("STRDT", str("x"), iri("http://www.w3.org/1999/02/22-rdf-syntax-ns#langString"))));
    CN_CHECK(fails(call2("STRDT", iri("http://example.org/a"), xsd("string"))));
    CN_CHECK(gives(call2("STRLANG", str("chat"), str("FR")), "\"chat\"@fr"));
    CN_CHECK(fails(call2("STRLANG", str("chat"), str(""))) && fails(call2("STRLANG", str("chat"), str("a b"))));
    CN_CHECK(gives(call1("DATATYPE", call2("STRLANG", str("chat"), str("fr"))),
                   "<http://www.w3.org/1999/02/22-rdf-syntax-ns#langString>"));
    CN_CHECK(gives(call1("DATATYPE", call2("STRDT", str("abc"), xsd("integer"))), "<" XSD "integer>"));
    CN_CHECK(gives(call1("DATATYPE", call2("STRDT", str("042"), xsd("int"))), "<" XSD "int>"));
    CN_CHECK(gives(call1(XSD "integer", call2("STRDT", str("042"), xsd("int"))), "42"));
    CN_CHECK(fails(call1(XSD "integer", call2("STRDT", str("abc"), xsd("int")))));
    CN_CHECK(gives(call1("ABS", constant(&(val_ref){.tag = FMT_TAG_INTEGER, .u.i = INT64_MIN})),
                   "\"9223372036854775808\"^^<" XSD "integer>"));
    CN_CHECK(gives(call2("SUMOF", constant(&(val_ref){.tag = FMT_TAG_INTEGER, .u.i = INT64_MAX}),
                         constant(&(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 1})),
                   "\"9223372036854775808\"^^<" XSD "integer>"));
    CN_CHECK(gives(call("SUMOF", 3,
                        (plan_ref[]){constant(&(val_ref){.tag = FMT_TAG_INTEGER, .u.i = INT64_MAX}),
                                     constant(&(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 1}),
                                     constant(&(val_ref){.tag = FMT_TAG_INTEGER, .u.i = -1})}),
                   "9223372036854775807"));
    CN_CHECK(gives(call1("TIMEZONE", call1(XSD "dateTime", str("2011-01-10T14:45:13-05:00"))),
                   "\"-PT5H\"^^<" XSD "dayTimeDuration>"));
    CN_CHECK(gives(call1("TIMEZONE", call1(XSD "dateTime", str("2011-01-10T12:30:00+05:30"))),
                   "\"PT5H30M\"^^<" XSD "dayTimeDuration>"));
    CN_CHECK(gives(call1("TIMEZONE", call1(XSD "dateTime", str("2011-01-10T12:30:00Z"))),
                   "\"PT0S\"^^<" XSD "dayTimeDuration>"));
    CN_CHECK(gives(call1(XSD "date", call1(XSD "dateTime", str("2011-01-10T14:45:13-05:00"))),
                   "\"2011-01-10-05:00\"^^<" XSD "date>"));
    CN_CHECK(
        gives(call1(XSD "date", call1(XSD "dateTime", str("2011-01-10T14:45:13Z"))), "\"2011-01-10Z\"^^<" XSD "date>"));
    /* a 3,000-byte lexical form is a temp large value: the literal's length counts it */
    plan_ref big = call("BIGSTR", 0, nullptr);
    CN_CHECK(gives(call1("STRLEN", call1("STR", call2("STRDT", big, iri(dt)))), "3000"));
    /* the datatype's id is interned on the wait too: the same row comes out after the wait */
    store_dbl.wait = true;
    uint32_t waits = store_dbl.waits;
    CN_CHECK(
        gives(call2("STRDT", str("abc"), iri("http://example.org/waited")), "\"abc\"^^<http://example.org/waited>"));
    CN_CHECK(store_dbl.waits > waits);
    store_dbl.wait = false;
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_sparql_literals)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, literals_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void float_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    sd_reset();
    CN_CHECK(gives(call1(XSD "float", str("2.5")), "\"2.5E0\"^^<" XSD "float>"));
    CN_CHECK(gives(call1(XSD "float", str("0.1")), "\"1.0E-1\"^^<" XSD "float>"));
    CN_CHECK(
        gives(call1(XSD "float", constant(&(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 3})), "\"3.0E0\"^^<" XSD "float>"));
    CN_CHECK(fails(call1(XSD "float", str("abc"))));
    CN_CHECK(gives(call1(XSD "float", str("INF")), "\"INF\"^^<" XSD "float>"));
    CN_CHECK(gives(call1("STR", call1(XSD "float", str("2.5"))), "'2.5E0'"));
    CN_CHECK(gives(call1("DATATYPE", call1(XSD "float", str("2.5"))), "<" XSD "float>"));
    CN_CHECK(gives(call1("ISNUMERIC", call1(XSD "float", str("2.5"))), "true"));
    CN_CHECK(gives(call1("ISNUMERIC", call2("STRDT", str("abc"), xsd("float"))), "false"));
    CN_CHECK(gives(call1("ISNUMERIC", call2("STRDT", str("2.5"), xsd("float"))), "true"));
    CN_CHECK(gives(call1("ABS", call1(XSD "float", str("-2.5"))), "\"2.5E0\"^^<" XSD "float>"));
    CN_CHECK(gives(call1("CEIL", call1(XSD "float", str("2.5"))), "\"3.0E0\"^^<" XSD "float>"));
    CN_CHECK(gives(call1("FLOOR", call1(XSD "float", str("-2.5"))), "\"-3.0E0\"^^<" XSD "float>"));
    CN_CHECK(gives(call1("ROUND", call1(XSD "float", str("2.5"))), "\"3.0E0\"^^<" XSD "float>"));
    CN_CHECK(gives(call1("ROUND", call1(XSD "float", str("-2.5"))), "\"-2.0E0\"^^<" XSD "float>"));
    CN_CHECK(gives(call1("ABS", call1(XSD "float", str("-INF"))), "\"INF\"^^<" XSD "float>"));
    CN_CHECK(gives(call1(XSD "integer", call1(XSD "float", str("2.9"))), "2"));
    CN_CHECK(fails(call1("ABS", call2("STRDT", str("abc"), xsd("float")))));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_sparql_float)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, float_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A 3,000-digit positive integer, built by the host function BIGDIGITS. */
static cn_status big_digits(struct exec_ctx *ctx, const val_ref *, uint32_t, val_ref *out)
{
    struct fn_out result;
    uint8_t chunk[100];
    cn_status status = CN_OK;
    memset(chunk, '7', sizeof chunk);
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    for (uint32_t i = 0; i < 30 && status == CN_OK; i++) status = fn_out_add(&result, chunk, sizeof chunk);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

static void derived_ints_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    sd_reset();
    CN_CHECK(gives(call1("ISNUMERIC", call2("STRDT", str("042"), xsd("int"))), "true"));
    CN_CHECK(gives(call1("ISNUMERIC", call2("STRDT", str("abc"), xsd("int"))), "false"));
    CN_CHECK(gives(call1("ISNUMERIC", call2("STRDT", str("9223372036854775808"), xsd("unsignedLong"))), "true"));
    CN_CHECK(gives(call1("ABS", call2("STRDT", str("-042"), xsd("int"))), "42"));
    CN_CHECK(gives(call1("ABS", call2("STRDT", str("-0042"), xsd("negativeInteger"))), "42"));
    CN_CHECK(gives(call1("CEIL", call2("STRDT", str("042"), xsd("short"))), "42"));
    CN_CHECK(gives(call1("FLOOR", call2("STRDT", str("-042"), xsd("nonPositiveInteger"))), "-42"));
    CN_CHECK(gives(call1("ROUND", call2("STRDT", str("0042"), xsd("unsignedByte"))), "42"));
    CN_CHECK(gives(call1("ABS", call2("STRDT", str("-0009223372036854775808"), xsd("long"))),
                   "\"9223372036854775808\"^^<" XSD "integer>"));
    CN_CHECK(gives(call1("ABS", call2("STRDT", str("9223372036854775808"), xsd("unsignedLong"))),
                   "\"9223372036854775808\"^^<" XSD "integer>"));
    CN_CHECK(gives(call1("ROUND", call2("STRDT", str("18446744073709551615"), xsd("unsignedLong"))),
                   "\"18446744073709551615\"^^<" XSD "integer>"));
    static const char forty[] = "1234567890123456789012345678901234567890";
    CN_CHECK(gives(call2("STRDT", str(forty), xsd("nonNegativeInteger")),
                   "\"1234567890123456789012345678901234567890\"^^<" XSD "nonNegativeInteger>"));
    CN_CHECK(gives(call2("STRDT", str("-1234567890123456789012345678901234567890"), xsd("negativeInteger")),
                   "\"-1234567890123456789012345678901234567890\"^^<" XSD "negativeInteger>"));
    CN_CHECK(fails(call2("STRDT", str("-1234567890123456789012345678901234567890"), xsd("nonNegativeInteger"))));
    CN_CHECK(
        gives(call1("ABS", call2("STRDT", str("-1234567890123456789012345678901234567890"), xsd("negativeInteger"))),
              "\"1234567890123456789012345678901234567890\"^^<" XSD "integer>"));
    CN_CHECK(gives(call1(XSD "integer", call2("STRDT", str(forty), xsd("nonNegativeInteger"))),
                   "\"1234567890123456789012345678901234567890\"^^<" XSD "integer>"));
    CN_CHECK(gives(call2("STRDT", str("-0"), xsd("nonPositiveInteger")), "\"-0\"^^<" XSD "nonPositiveInteger>"));
    CN_CHECK(gives(call2("STRDT", str("-0"), xsd("nonNegativeInteger")), "\"-0\"^^<" XSD "nonNegativeInteger>"));
    CN_CHECK(gives(call2("STRDT", str("5"), xsd("int")), "\"5\"^^<" XSD "int>"));
    CN_CHECK(fails(call2("STRDT", str("-0"), xsd("positiveInteger"))));
    CN_CHECK(fails(call2("STRDT", str("+0"), xsd("positiveInteger"))));
    CN_CHECK(fails(call2("STRDT", str("-0"), xsd("negativeInteger"))));
    register_host("BIGDIGITS", big_digits, 0, 0);
    CN_CHECK(gives(call1("STRLEN", call1("STR", call2("STRDT", call("BIGDIGITS", 0, nullptr), xsd("positiveInteger")))),
                   "3000"));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_sparql_derived_ints)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, derived_ints_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void bnode_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    sd_reset();
    CN_CHECK(gives(call1("ISBLANK", call("BNODE", 0, nullptr)), "true"));
    CN_CHECK(gives(call2("SAMETERM", call("BNODE", 0, nullptr), call("BNODE", 0, nullptr)), "false"));
    CN_CHECK(store_dbl.seq_calls == 3 && store_dbl.seq_last == FMT_SEQ_TERM && store_dbl.seq_graph == 0);
    store_dbl.read_only = true;
    uint32_t calls = store_dbl.seq_calls;
    CN_CHECK(gives2(call("BNODE", 0, nullptr), call("BNODE", 0, nullptr), "_:b9223372036854775808,_:b9223372036854775809"));
    CN_CHECK(store_dbl.seq_calls == calls);
    store_dbl.read_only = false;
    CN_CHECK(gives2(call("BNODE", 0, nullptr), call("BNODE", 0, nullptr), "_:b4,_:b5"));
    CN_CHECK(store_dbl.seq_calls == calls + 2);
    store_dbl.wait = true;
    uint32_t waits = store_dbl.waits;
    CN_CHECK(gives(call1("ISBLANK", call("BNODE", 0, nullptr)), "true"));
    CN_CHECK(store_dbl.waits > waits);
    store_dbl.wait = false;
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_sparql_bnode)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, bnode_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
