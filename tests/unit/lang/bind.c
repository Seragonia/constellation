/* The binder pieces: integer literals at both int64 ends, the scope table, suggestions, signatures, error tables and
 * the node of an operator procedure. */
#include "exec.h"
#include "lang_test.h"

/* The int64 of the first token of text, or the error's detail as a negative number. */
static int64_t integer_of(struct lang_test *test, const char *text, uint32_t flags, bool negative, cn_status *status)
{
    cn_slice slice = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&slice);
    struct lang_scan_table table = lang_test_table(flags, LANG_IDENT_GREMLIN);
    struct lang_scanner *scan = &test->scanner;
    lang_scan_open(scan, &test->base.ctx, &test->arena, &src, &table);
    struct lang_token token;
    int64_t value = 0;
    *status = lang_scan_next(scan, &token);
    if (*status == CN_OK) *status = bind_integer(scan, &token, negative, &value);
    lang_scan_close(scan);
    return value;
}

static bool integer_is(struct lang_test *test, const char *text, bool negative, int64_t want)
{
    uint32_t flags = LANG_TEST_CYPHER_FLAGS | LANG_SCAN_NUMBER_UNDERSCORE;
    cn_status status = CN_OK;
    int64_t got = integer_of(test, text, flags, negative, &status);
    if (status == CN_OK && got == want) return true;
    printf("  %s%s: status %u value %lld\n", negative ? "-" : "", text, status, (long long)got);
    return false;
}

static bool overflows(struct lang_test *test, const char *text, uint32_t flags, bool negative)
{
    cn_status status = CN_OK;
    (void)integer_of(test, text, flags, negative, &status);
    return status == CN_ERR_SYNTAX && test->base.error.detail == LANG_DETAIL_INTEGER_OVERFLOW &&
           test->base.error.position == 0;
}

static void ends_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    uint32_t cypher = LANG_TEST_CYPHER_FLAGS | LANG_SCAN_NUMBER_UNDERSCORE;
    uint32_t gremlin =
        LANG_SCAN_NUMBER_HEX | LANG_SCAN_NUMBER_OCTAL_0 | LANG_SCAN_NUMBER_SUFFIX | LANG_SCAN_NUMBER_UNDERSCORE;
    CN_CHECK(integer_is(test, "9223372036854775807", false, INT64_MAX));
    CN_CHECK(integer_is(test, "9223372036854775808", true, INT64_MIN));
    CN_CHECK(integer_is(test, "0x7FFFFFFFFFFFFFFF", false, INT64_MAX));
    CN_CHECK(integer_is(test, "0x8000000000000000", true, INT64_MIN));
    CN_CHECK(integer_is(test, "0o777777777777777777777", false, INT64_MAX));
    CN_CHECK(integer_is(test, "0o1000000000000000000000", true, INT64_MIN));
    CN_CHECK(integer_is(test, "9_223_372_036_854_775_807", false, INT64_MAX));
    CN_CHECK(integer_is(test, "0", true, 0));
    CN_CHECK(overflows(test, "9223372036854775808", cypher, false));
    CN_CHECK(overflows(test, "9223372036854775809", cypher, true));
    CN_CHECK(overflows(test, "0x8000000000000000", cypher, false));
    CN_CHECK(overflows(test, "0x8000000000000001", cypher, true));
    CN_CHECK(overflows(test, "0o1000000000000000000000", cypher, false));
    CN_CHECK(overflows(test, "0o1000000000000000000001", cypher, true));
    CN_CHECK(overflows(test, "18446744073709551616", cypher, false));
    // C-style octal and suffixes in Gremlin.
    cn_status status = CN_OK;
    CN_CHECK(integer_of(test, "0777777777777777777777L", gremlin, false, &status) == INT64_MAX && status == CN_OK);
    CN_CHECK(integer_of(test, "01000000000000000000000", gremlin, true, &status) == INT64_MIN && status == CN_OK);
    CN_CHECK(overflows(test, "01000000000000000000000", gremlin, false));
    CN_CHECK(integer_of(test, "0x7fff_ffff_ffff_ffffl", gremlin, false, &status) == INT64_MAX && status == CN_OK);
}

CN_TEST(u_lang_number_ends)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, ends_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

/* "0x", then 10,000 zeros, then the digits of arg: a literal longer than any window. */
static uint8_t long_hex_gen(uint64_t off, uint64_t)
{
    static const char tail[] = "7FFFFFFFFFFFFFFF";
    if (off < 2) return (uint8_t)"0x"[off];
    if (off < 10002) return '0';
    return (uint8_t)tail[off - 10002];
}

static uint8_t long_dec_gen(uint64_t off, uint64_t)
{
    return off == 0 ? '1' : '0';
}

static void big_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    uint32_t cypher = LANG_TEST_CYPHER_FLAGS;
    // Both ends valid with the minus folded in; one past them an error at the literal.
    CN_CHECK(overflows(test, "9223372036854775808", cypher, false));
    CN_CHECK(integer_is(test, "9223372036854775808", true, INT64_MIN));
    CN_CHECK(integer_is(test, "0x8000000000000000", true, INT64_MIN));
    struct lang_scan_table table = lang_test_table(cypher, LANG_IDENT_XID);
    struct lang_test_gen hex = {long_hex_gen, 0}, dec = {long_dec_gen, 0};
    struct base_src src = lang_test_gen_src(&hex, 10002 + 16);
    struct lang_scanner *scan = &test->scanner;
    struct lang_token token;
    int64_t value = 0;
    lang_scan_open(scan, &test->base.ctx, &test->arena, &src, &table);
    CN_CHECK(lang_scan_next(scan, &token) == CN_OK && token.len == 10018);
    CN_CHECK(bind_integer(scan, &token, false, &value) == CN_OK && value == INT64_MAX);
    lang_scan_close(scan);
    src = lang_test_gen_src(&dec, 10000);
    lang_scan_open(scan, &test->base.ctx, &test->arena, &src, &table);
    CN_CHECK(lang_scan_next(scan, &token) == CN_OK && token.kind == LANG_TOK_INTEGER);
    CN_CHECK(bind_integer(scan, &token, true, &value) == CN_ERR_SYNTAX &&
             test->base.error.detail == LANG_DETAIL_INTEGER_OVERFLOW);
    lang_scan_close(scan);
}

CN_TEST(u_lang_big_integer_token)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, big_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

static const uint8_t bind_key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

static cn_status declare(struct binder *binder, const char *name, uint8_t kind, struct bind_sym *out)
{
    plan_ref record = 0;
    CN_TRY(bind_name_new(binder, (const uint8_t *)name, strlen(name), &record));
    return bind_declare(binder, record, kind, out);
}

/* A lang_name over the bytes of a fresh record. */
static cn_status name_of(struct binder *binder, const char *text, struct lang_name *out)
{
    plan_ref record = 0;
    struct plan_name name;
    void *ptr = nullptr;
    CN_TRY(bind_name_new(binder, (const uint8_t *)text, strlen(text), &record));
    CN_TRY(plan_arena_pin(binder->arena, record, &ptr));
    memcpy(&name, ptr, sizeof name);
    plan_arena_unpin(binder->arena, record);
    *out = (struct lang_name){.len = name.len, .u.inline_bytes = name.bytes};
    return CN_OK;
}

static void scope_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    struct binder binder;
    struct bind_sym sym;
    struct lang_name name;
    CN_CHECK(bind_open(&binder, &test->arena, &test->base.ctx, bind_key) == CN_OK);
    // 100,000 distinct names in one scope, each found again.
    char text[32];
    for (uint32_t i = 0; i < 100000; i++) {
        snprintf(text, sizeof text, "v%u", i);
        CN_CHECK(declare(&binder, text, BIND_KIND_VALUE, &sym) == CN_OK && !sym.bound);
    }
    for (uint32_t i = 0; i < 100000; i += 7) {
        snprintf(text, sizeof text, "v%u", i);
        CN_CHECK(name_of(&binder, text, &name) == CN_OK);
        CN_CHECK(bind_resolve(&binder, &name, BIND_KIND_ANY, &sym) == CN_OK && sym.bound &&
                 sym.kind == BIND_KIND_VALUE);
    }
    // 100,000 nested scopes, each shadowing x; the innermost wins, popping restores the outer ones.
    for (uint32_t i = 0; i < 100000; i++) {
        CN_CHECK(bind_scope_push(&binder) == CN_OK);
        binder.clause = i;
        CN_CHECK(declare(&binder, "x", i % 2 ? BIND_KIND_NODE : BIND_KIND_VALUE, &sym) == CN_OK && !sym.bound);
    }
    CN_CHECK(name_of(&binder, "x", &name) == CN_OK);
    CN_CHECK(bind_resolve(&binder, &name, BIND_KIND_ANY, &sym) == CN_OK && sym.declared_at == 99999);
    for (uint32_t i = 0; i < 99999; i++) CN_CHECK(bind_scope_pop(&binder) == CN_OK);
    CN_CHECK(bind_resolve(&binder, &name, BIND_KIND_ANY, &sym) == CN_OK && sym.declared_at == 0);
    CN_CHECK(bind_scope_pop(&binder) == CN_OK);
    CN_CHECK(bind_resolve(&binder, &name, BIND_KIND_ANY, &sym) == CN_OK && !sym.bound);
    // Same scope, same kind: the same entry; another kind: an error naming the variable.
    CN_CHECK(bind_scope_push(&binder) == CN_OK);
    struct bind_sym first, again;
    CN_CHECK(declare(&binder, "n", BIND_KIND_NODE, &first) == CN_OK);
    CN_CHECK(declare(&binder, "n", BIND_KIND_NODE, &again) == CN_OK && again.bound && again.entry == first.entry);
    CN_CHECK(declare(&binder, "n", BIND_KIND_RELATIONSHIP, &again) == CN_ERR_SEMANTIC &&
             test->base.error.detail == LANG_DETAIL_VARIABLE_ALREADY_BOUND && test->base.error.name_len == 1);
    CN_CHECK(name_of(&binder, "n", &name) == CN_OK);
    CN_CHECK(bind_resolve(&binder, &name, BIND_KIND_PATH, &sym) == CN_ERR_SEMANTIC &&
             test->base.error.detail == LANG_DETAIL_VARIABLE_TYPE_CONFLICT);
    CN_CHECK(bind_scope_pop(&binder) == CN_OK);
    CN_CHECK(bind_scope_pop(&binder) == CN_EOF);
    bind_close(&binder);
}

CN_TEST(u_lang_scope_linear)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, scope_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

/* The error's name and suggestions as "name: s1 s2 s3". */
static void diag_print(const struct base_error *err, char *out, size_t cap)
{
    int n = snprintf(out, cap, "%.*s:", err->name_len, (const char *)err->names[0]);
    for (uint32_t i = 0; i < err->suggestion_count && n > 0 && (size_t)n < cap; i++)
        n += snprintf(out + n, cap - (size_t)n, " %.*s", err->suggestion_len[i], (const char *)err->names[1 + i]);
}

static bool suggests(struct lang_test *test, struct binder *binder, const char *wrong, const char *want)
{
    struct lang_name name;
    if (name_of(binder, wrong, &name) != CN_OK) return false;
    cn_status status =
        bind_error(binder, CN_ERR_SEMANTIC, LANG_DETAIL_UNDEFINED_VARIABLE, CN_DIAG_UNKNOWN_NAME, 7, &name);
    char got[400];
    diag_print(&test->base.error, got, sizeof got);
    bool ok = status == CN_ERR_SEMANTIC && test->base.error.diag_kind == CN_DIAG_UNKNOWN_NAME &&
              test->base.error.position == 7 && test->base.error.phase == CN_PHASE_COMPILE && strcmp(got, want) == 0;
    if (!ok) printf("  %s\n  got:  %s\n  want: %s\n", wrong, got, want);
    return ok;
}

static void suggest_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    struct binder binder;
    struct bind_sym sym;
    CN_CHECK(bind_open(&binder, &test->arena, &test->base.ctx, bind_key) == CN_OK);
    static const char *const names[] = {"person", "persons", "pearson", "age", "x", "\xc3\xa9t\xc3\xa9", "movie"};
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++)
        CN_CHECK(declare(&binder, names[i], BIND_KIND_VALUE, &sym) == CN_OK);
    // A shadowed name is offered once.
    CN_CHECK(bind_scope_push(&binder) == CN_OK);
    CN_CHECK(declare(&binder, "person", BIND_KIND_NODE, &sym) == CN_OK);
    // One edit, one transposition, three edits; ties in byte order; case folded.
    CN_CHECK(suggests(test, &binder, "persn", "persn: person pearson persons"));
    CN_CHECK(suggests(test, &binder, "preson", "preson: person persons"));
    CN_CHECK(suggests(test, &binder, "PERSON", "PERSON: person pearson persons"));
    CN_CHECK(suggests(test, &binder, "mvoei", "mvoei: movie"));
    CN_CHECK(suggests(test, &binder, "personxyz", "personxyz: person persons"));
    CN_CHECK(suggests(test, &binder, "\xc3\x89TE", "\xc3\x89TE: \xc3\xa9t\xc3\xa9"));
    CN_CHECK(suggests(test, &binder, "zzzzzz", "zzzzzz:"));
    CN_CHECK(suggests(test, &binder, "y", "y: x"));
    // A name above 64 bytes: no suggestion, kept as its longest prefix of whole characters within 64 bytes.
    char long_name[80];
    memset(long_name, 'a', 63);
    memcpy(long_name + 63, "\xc3\xa9zz", 5);
    struct lang_name name;
    CN_CHECK(name_of(&binder, long_name, &name) == CN_OK);
    CN_CHECK(bind_error(&binder, CN_ERR_SEMANTIC, LANG_DETAIL_UNDEFINED_VARIABLE, CN_DIAG_UNKNOWN_NAME, 0, &name) ==
             CN_ERR_SEMANTIC);
    CN_CHECK(test->base.error.name_len == 63 && test->base.error.suggestion_count == 0);
    CN_CHECK(bind_error(&binder, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, CN_DIAG_SYNTAX, 3, nullptr) ==
                 CN_ERR_SYNTAX &&
             test->base.error.name_len == 0 && test->base.error.suggestion_count == 0);
    bind_close(&binder);
}

CN_TEST(u_bind_suggestions)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    // Two runs give the same answers.
    CN_CHECK(buf_test_run(&test.base.base, 1, suggest_body, &test));
    CN_CHECK(buf_test_run(&test.base.base, 1, suggest_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

static cn_status signature(const char *text, struct func_entry *entry, struct func_column *outputs, uint16_t cap,
                           struct base_error *err)
{
    cn_slice slice = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&slice);
    *entry = (struct func_entry){.outputs = outputs, .n_outputs = cap};
    return lang_signature_parse(&src, entry, err);
}

#define TAG(t) (1u << (t))

CN_TEST(u_lang_signature)
{
    struct func_entry func;
    struct func_column out[4];
    struct base_error err;
    const char *text = "ns.name(a :: INTEGER, b = -1 :: FLOAT?) :: STRING?";
    CN_CHECK(signature(text, &func, out, 4, &err) == CN_OK);
    CN_CHECK(func.name == text && func.name_len == 7 && func.argc_min == 1 && func.argc_max == 2 &&
             func.n_outputs == 0);
    CN_CHECK(func.arg_types[0] == TAG(FMT_TAG_INTEGER) &&
             func.arg_types[1] == (TAG(FMT_TAG_FLOAT) | TAG(FMT_TAG_NULL)));
    CN_CHECK(func.result_types == (TAG(FMT_TAG_STRING) | TAG(FMT_TAG_NULL)));
    text = "test.my.proc(in :: INTEGER) :: (out :: STRING?, `n m` :: LIST OF INTEGER, l :: LIST<LIST<NODE>>?)";
    CN_CHECK(signature(text, &func, out, 4, &err) == CN_OK);
    CN_CHECK(func.name_len == 12 && func.n_outputs == 3 && func.argc_min == 1 && func.argc_max == 1);
    CN_CHECK(out[0].name_len == 3 && memcmp(out[0].name, "out", 3) == 0 &&
             out[0].types == (TAG(FMT_TAG_STRING) | TAG(FMT_TAG_NULL)));
    CN_CHECK(out[1].name_len == 5 && out[1].types == TAG(FMT_TAG_LIST));
    CN_CHECK(out[2].types == (TAG(FMT_TAG_LIST) | TAG(FMT_TAG_NULL)));
    CN_CHECK(signature("p() :: VOID", &func, out, 4, &err) == CN_OK && func.n_outputs == 0 && func.result_types == 0);
    CN_CHECK(signature("p() :: ()", &func, out, 4, &err) == CN_OK && func.n_outputs == 0 && func.argc_max == 0);
    CN_CHECK(signature("p(a :: any, b :: Number) :: boolean", &func, out, 4, &err) == CN_OK &&
             func.arg_types[0] == PLAN_TYPE_ANY_TAGS && func.result_types == (TAG(FMT_TAG_FALSE) | TAG(FMT_TAG_TRUE)));
    CN_CHECK(signature("p(a :: WIDGET) :: INTEGER", &func, out, 4, &err) == CN_ERR_ARGUMENT && err.position == 7);
    CN_CHECK(signature("p(a :: INTEGER", &func, out, 4, &err) == CN_ERR_SYNTAX && err.position == 14);
    CN_CHECK(signature("p(a = 1 :: INTEGER, b :: INTEGER) :: INTEGER", &func, out, 4, &err) == CN_ERR_SYNTAX);
    CN_CHECK(signature("p() :: (a :: INTEGER, b :: INTEGER)", &func, out, 1, &err) == CN_ERR_SYNTAX);
    CN_CHECK(signature("p() :: INTEGER extra", &func, out, 4, &err) == CN_ERR_SYNTAX && err.position == 15);
    struct lang_test_gen gen = {nullptr, 0};
    struct base_src generated = lang_test_gen_src(&gen, 3);
    CN_CHECK(lang_signature_parse(&generated, &func, &err) == CN_ERR_ARGUMENT);
}

CN_TEST(u_lang_error_find)
{
    static const struct lang_error_map rows[] = {
        {1, CN_ERR_ARGUMENT, "", "A", nullptr},
        {1, CN_ERR_ARGUMENT, "sum", "B", "sum of %1"},
        {4, CN_ERR_TYPE, "", "C", nullptr},
    };
    struct lang_frontend frontend = {.errors = rows, .error_count = 3};
    CN_CHECK(lang_error_find(&frontend, 1, "sum") == &rows[1]);
    CN_CHECK(lang_error_find(&frontend, 1, "avg") == &rows[0]);
    CN_CHECK(lang_error_find(&frontend, 1, nullptr) == &rows[0]);
    CN_CHECK(lang_error_find(&frontend, 4, "sum") == &rows[2]);
    CN_CHECK(lang_error_find(&frontend, 2, "") == nullptr);
    CN_CHECK(lang_error_find(&frontend, 5, "") == nullptr);
}

static cn_status analyze_open(exec_op *, struct exec_ctx *)
{
    return CN_OK;
}

/* db.analyze binds to an Analyze node writing (CATALOG, 0), as opt registers it, and its graph. */
static void procedure_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    // unit_lang has no opt, so the test registers the decl opt_register gives Analyze.
    static const exec_vtab vtab = {.open = analyze_open};
    struct exec_op_decl decl = {.min_slabs = 6, .want_slabs = 6, .flags = EXEC_OP_WRITES};
    decl.effects.inline_entries[0] = (struct plan_effect){.kind = PLAN_EFFECT_CATALOG, .id = 0};
    CN_CHECK(exec_op_register(PLAN_OP_ANALYZE, &vtab, &decl) == CN_OK);
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    struct binder binder;
    CN_CHECK(bind_open(&binder, &test->arena, &test->base.ctx, bind_key) == CN_OK);
    binder.funcs = funcs;
    struct lang_name name;
    CN_CHECK(name_of(&binder, "db.analyze", &name) == CN_OK);
    const struct func_entry *entry = nullptr;
    uint32_t id = 0;
    CN_CHECK(bind_func_lookup(&binder, CN_LANG_OPENCYPHER, &name, 0, &entry, &id) == CN_OK);
    plan_ref node = 0;
    CN_CHECK(bind_procedure_node(&binder, entry, id, 0, 0, 5, &node) == CN_OK);
    struct plan_node *pinned = nullptr;
    CN_CHECK(plan_node_pin(&test->arena, node, &pinned) == CN_OK);
    CN_CHECK(pinned->op == PLAN_OP_ANALYZE);
    void *params = nullptr;
    CN_CHECK(plan_arena_pin(&test->arena, pinned->params, &params) == CN_OK);
    const struct plan_procedure_call *call = params;
    CN_CHECK(call->func == id && call->mode == FUNC_FX_WRITES && call->graph == 5 && call->args == 0);
    plan_arena_unpin(&test->arena, pinned->params);
    uint64_t writes = 0, reads = 0;
    struct plan_effect first, second;
    CN_CHECK(plan_effect_count(&test->arena, &pinned->writes, &writes) == CN_OK && writes == 2);
    CN_CHECK(plan_effect_count(&test->arena, &pinned->reads, &reads) == CN_OK && reads == 0);
    CN_CHECK(plan_effect_at(&test->arena, &pinned->writes, 0, &first) == CN_OK &&
             plan_effect_at(&test->arena, &pinned->writes, 1, &second) == CN_OK);
    CN_CHECK(first.kind == PLAN_EFFECT_CATALOG && first.id == 0 && second.kind == PLAN_EFFECT_GRAPH && second.id == 5);
    plan_node_unpin(&test->arena, node);
    // A scalar function is no operator.
    CN_CHECK(name_of(&binder, "abs", &name) == CN_OK);
    CN_CHECK(bind_func_lookup(&binder, CN_LANG_OPENCYPHER, &name, 1, &entry, &id) == CN_OK);
    CN_CHECK(bind_procedure_node(&binder, entry, id, 0, 0, 5, &node) == CN_ERR_INTERNAL);
    bind_close(&binder);
    exec_funcs_close(funcs);
}

CN_TEST(u_bind_procedure_effects)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, procedure_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

static cn_status deferring_step(struct lang_compile *comp, bool *done)
{
    lang_compile_defer(comp);
    *done = true;
    return CN_OK;
}

/* A front end that defers ends the compile done, with no plan and no validation. */
static void defer_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    static const struct lang_frontend frontend = {.step = deferring_step};
    static struct lang_compile compile;
    static struct exec_ctx ctx; // larger than a test frame may be
    ctx = (struct exec_ctx){.run = test->base.ctx, .arena = &test->arena};
    memset(&compile, 0, sizeof compile); // a compound literal would put the 10 KB struct on the stack
    compile.frontend = &frontend;
    compile.ctx = &ctx;
    bool done = false;
    CN_CHECK(!lang_compile_deferred(&compile));
    CN_CHECK(lang_compile_step(&compile, &done) == CN_OK && done);
    CN_CHECK(lang_compile_deferred(&compile) && lang_compile_result(&compile) == 0);
    CN_CHECK(lang_compile_step(&compile, &done) == CN_OK && done);
}

CN_TEST(u_lang_compile_defer)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, defer_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

/* u_lang_bound_graph: outside a transaction the statement's bound graph is the default graph's instance, 1. */
static void bound_graph_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    static struct lang_compile compile;
    static struct exec_ctx ctx; // larger than a test frame may be
    ctx = (struct exec_ctx){.run = test->base.ctx, .arena = &test->arena};
    memset(&compile, 0, sizeof compile); // a compound literal would put the 10 KB struct on the stack
    compile.ctx = &ctx;
    uint64_t graph = 0;
    CN_CHECK(lang_bound_graph(&compile, &graph) == CN_OK && graph == 1);
}

CN_TEST(u_lang_bound_graph)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, bound_graph_body, &test));
    CN_CHECK(lang_test_stop(&test));
}
