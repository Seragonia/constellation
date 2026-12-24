/* Helpers for the Gremlin front-end tests: one statement through the three phases in bounded turns, and tree and plan
 * queries. */
#ifndef CN_GREMLIN_TEST_H
#define CN_GREMLIN_TEST_H

#include "exec.h"
#include "gremlin_internal.h"
#include "plan_test.h"

#include <string.h>

/* Runs the statement through parse and check, and through lowering over the registry funcs when lower is set, each
 * phase in turns of 256 units. *state keeps the tree and plan. */
enum : uint64_t { GREMLIN_TEST_GRAPH = 7 }; /* non-zero, so a record left on graph 0 shows */
/* The table that counts the temp large values of long names and literals. A test that lowers them opens it. */
static struct exec_lobs *gremlin_test_lobs;
/* The parameter values of the execute that a test lowers with. Null compiles as a prepare does. */
static cn_status (*gremlin_test_param)(void *param_ctx, uint32_t index, val_ref *out);

static inline cn_status gremlin_test_run_funcs(struct plan_test *test, const struct exec_funcs *funcs, const char *text,
                                               bool lower, struct gremlin_state *state)
{
    cn_slice bytes = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&bytes);
    static struct lang_scanner scanner; // larger than a test frame may be; tests compile on one worker
    static struct lang_parser parser;
    static struct binder binder;
    static const struct lang_scan_table table = GREMLIN_SCAN_TABLE;
    static const uint8_t key[16] = {0};
    lang_scan_open(&scanner, &test->base.ctx, &test->arena, &src, &table);
    lang_parser_open(&parser, &scanner, &test->arena);
    cn_status status = bind_open(&binder, &test->arena, &test->base.ctx, key);
    binder.funcs = funcs;
    binder.lobs = gremlin_test_lobs;
    *state = (struct gremlin_state){.graph = GREMLIN_TEST_GRAPH, .param = gremlin_test_param};
    uint8_t last = lower ? GREMLIN_PHASE_DONE : GREMLIN_PHASE_LOWER;
    while (status == CN_OK && state->phase != last) {
        state->budget = 256; // small turns, so every phase resumes on long statements
        switch (state->phase) {
        case GREMLIN_PHASE_PARSE:
            status = gremlin_parse(&parser, state);
            if (status == CN_OK) status = gremlin_check_start(&parser, state);
            break;
        case GREMLIN_PHASE_CHECK: status = gremlin_check(&parser, state); break;
        default: status = gremlin_lower(&parser, &binder, &test->arena, state); break;
        }
        plan_arena_unpin_all(&test->arena);
        if (status == CN_OK) state->phase++;
        if (status == LANG_YIELD) status = CN_OK;
    }
    bind_name_index_close(&state->param_index);
    bind_close(&binder);
    lang_parser_close(&parser);
    lang_scan_close(&scanner);
    return status;
}

static inline cn_status gremlin_test_run(struct plan_test *test, const char *text, bool lower,
                                         struct gremlin_state *state)
{
    return gremlin_test_run_funcs(test, nullptr, text, lower, state);
}

/* Lowers text, registering a stand-in for each registry function that it reports missing. The plan's shape is thus
 * checked now, and the same test runs over exec's entries once they exist. *stubs counts the stand-ins. */
static inline cn_status gremlin_test_lower_stubbed(struct plan_test *test, struct exec_funcs *funcs, const char *text,
                                                   struct gremlin_state *state, uint32_t *stubs)
{
    enum { NAMES = 256, NAME_MAX_BYTES = 40 };
    static char names[NAMES][NAME_MAX_BYTES];
    static uint32_t used;
    static const char prefix[] = "the Gremlin step needs the registry function ";
    static const char *const aggregates[] = {"count", "sum",   "min",  "max",  "mean",
                                             "fold",  "group", "tree", "tail", "sample"};
    *stubs = 0;
    for (;;) {
        cn_status status = gremlin_test_run_funcs(test, funcs, text, true, state);
        const char *message = test->base.error.message;
        if (status != CN_ERR_UNSUPPORTED || strncmp(message, prefix, sizeof prefix - 1) != 0 || used == NAMES)
            return status;
        const char *name = message + sizeof prefix - 1, *space = strchr(name, ' ');
        size_t len = space == nullptr ? 0 : (size_t)(space - name);
        if (len == 0 || len >= NAME_MAX_BYTES) return status;
        memcpy(names[used], name, len);
        names[used][len] = 0;
        struct func_entry entry = {.name = names[used++],
                                   .name_len = (uint32_t)len,
                                   .langs = 1u << CN_LANG_GREMLIN,
                                   .result_types = UINT32_MAX,
                                   .argc_max = UINT16_MAX,
                                   .kind = FUNC_SCALAR,
                                   .flags = FUNC_DETERMINISTIC};
        for (uint32_t i = 0; i < 8; i++) entry.arg_types[i] = UINT32_MAX;
        for (size_t i = 0; i < sizeof aggregates / sizeof aggregates[0]; i++)
            if (strcmp(entry.name, aggregates[i]) == 0) entry.kind = FUNC_AGGREGATE;
        if (exec_func_register(funcs, &entry) != CN_OK) return status;
        (*stubs)++;
    }
}

/* Whether a call node under root matched alternative alt. */
static inline bool gremlin_test_has_alt(struct plan_test *test, plan_ref root, uint32_t alt)
{
    enum { STACK = 4096 };
    static plan_ref stack[STACK];
    uint32_t depth = 0;
    stack[depth++] = root;
    while (depth > 0) {
        plan_ref ref = stack[--depth];
        if (ref == 0) continue;
        struct lang_ast ast;
        if (gremlin_ast_get(&test->arena, ref, &ast) != CN_OK) return false;
        if (ast.kind == GREMLIN_AST_CALL && (ast.flags >> GREMLIN_ALT_SHIFT) == alt + 1) return true;
        uint64_t count = 0;
        if (ast.children != 0 && plan_list_count(&test->arena, ast.children, &count) != CN_OK) return false;
        for (uint64_t i = 0; i < count && depth < STACK; i++)
            if (plan_list_get(&test->arena, ast.children, i, &stack[depth++]) != CN_OK) return false;
    }
    return false;
}

#endif
