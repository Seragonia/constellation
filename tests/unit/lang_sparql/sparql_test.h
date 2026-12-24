/* Helpers for the SPARQL front-end tests: an arena over the tmp test space, a whole parse, and tree queries. */
#ifndef CN_SPARQL_TEST_H
#define CN_SPARQL_TEST_H

#include "exec.h"
#include "plan_test.h"
#include "sparql.h"
#include "sparql_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Parses and checks text in bounded turns. *root is the Request node on success, and *turns counts the turns. */
static inline cn_status sparql_test_parse_n(struct plan_test *test, const char *text, uint64_t len, plan_ref *root,
                                            uint32_t *turns)
{
    cn_slice bytes = {(const uint8_t *)text, len};
    struct base_src src = base_src_slice(&bytes);
    static struct lang_scanner scanner; // larger than a test frame may be; tests parse on one worker
    lang_scan_open(&scanner, &test->base.ctx, &test->arena, &src, &sparql_scan_table);
    static struct sparql_parse parse;
    sparql_parse_open(&parse, &scanner, &test->arena);
    cn_status status;
    uint32_t n = 0;
    do {
        status = sparql_parse_step(&parse);
        plan_arena_unpin_all(&test->arena);
        n++;
    } while (status == LANG_YIELD);
    if (status == CN_OK) {
        static const uint8_t key[16] = {1};
        struct sparql_syms syms;
        static struct sparql_check check;
        status = sparql_syms_open(&syms, &test->arena, &test->base.ctx, key);
        sparql_check_open(&check, &parse, &syms, nullptr);
        while (status == CN_OK || status == LANG_YIELD) {
            status = sparql_check_step(&check);
            plan_arena_unpin_all(&test->arena);
            n++;
            if (status == CN_OK) break;
        }
        sparql_check_close(&check);
        sparql_syms_close(&syms);
    }
    *root = status == CN_OK ? parse.root : 0;
    if (turns != nullptr) *turns = n;
    sparql_parse_close(&parse);
    lang_scan_close(&scanner);
    return status;
}

/* The bytes of a file, or nullptr. The caller frees them. */
static inline char *sparql_test_read_file(const char *path, uint64_t *len)
{
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return nullptr;
    char *text = nullptr;
    long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    if (size >= 0 && fseek(file, 0, SEEK_SET) == 0) text = malloc((size_t)size + 1);
    if (text != nullptr && fread(text, 1, (size_t)size, file) != (size_t)size) {
        free(text);
        text = nullptr;
    }
    fclose(file);
    *len = text != nullptr ? (uint64_t)size : 0;
    return text;
}

/* Splits a case-list line "kind<TAB>file<TAB>name" in place. False when it has fewer fields. */
static inline bool sparql_test_case_fields(char *line, char **kind, char **path, char **name)
{
    char *end = strpbrk(line, "\r\n");
    if (end != nullptr) *end = 0;
    char *tab1 = strchr(line, '\t');
    char *tab2 = tab1 != nullptr ? strchr(tab1 + 1, '\t') : nullptr;
    if (tab2 == nullptr) return false;
    *tab1 = *tab2 = 0;
    *kind = line;
    *path = tab1 + 1;
    *name = tab2 + 1;
    return true;
}

/* Compiles text through the core driver with the registry funcs, in its own turns, which *turns counts. */
static inline cn_status sparql_test_compile(struct plan_test *test, const struct exec_funcs *funcs, const char *text,
                                            uint64_t len, plan_ref *root, uint32_t *turns)
{
    static struct lang_compile compile; // holds the scanner and parser, larger than a test frame may be
    struct exec_ctx ctx = {.run = test->base.ctx, .arena = &test->arena, .funcs = funcs};
    cn_slice bytes = {(const uint8_t *)text, len};
    struct base_src src = base_src_slice(&bytes);
    test->base.error = (struct base_error){0};
    // The temp large values of the statement. A literal too long for one arena object becomes one.
    cn_status status = exec_lobs_open(&ctx.lobs, &test->base.ctx);
    if (status == CN_OK) status = lang_compile_open(&compile, &ctx, CN_LANG_SPARQL, &src, nullptr);
    bool done = false;
    uint32_t n = 0;
    while (status == CN_OK && !done) {
        status = lang_compile_step(&compile, &done);
        n++;
    }
    *root = lang_compile_result(&compile);
    if (turns != nullptr) *turns = n;
    lang_compile_close(&compile);
    if (ctx.lobs != nullptr) exec_lobs_close(ctx.lobs);
    return status;
}

/* Whether status refuses a SPARQL function that the registry indeed lacks, so that the case turns green when the
 * function lands. */
static inline bool sparql_test_function_pending(struct plan_test *test, const struct exec_funcs *funcs,
                                                cn_status status)
{
    static const char prefix[] = "the SPARQL function ";
    const char *message = test->base.error.message;
    if (status != CN_ERR_UNSUPPORTED || strncmp(message, prefix, sizeof prefix - 1) != 0) return false;
    const char *name = message + sizeof prefix - 1, *space = strchr(name, ' ');
    unsigned argc = 0;
    if (space == nullptr || sscanf(space, " with %u arguments", &argc) != 1) return false;
    cn_slice slice = {(const uint8_t *)name, (size_t)(space - name)};
    const struct func_entry *entry = nullptr;
    return exec_func_find(funcs, CN_LANG_SPARQL, slice, argc, &entry) == CN_ERR_NOT_FOUND;
}

/* Compiles text, registering a stand-in for each SPARQL function that the registry lacks, so that the shape of the plan
 * can be checked before exec registers that function. *stubs counts the stand-ins added. */
static inline cn_status sparql_test_compile_stubbed(struct plan_test *test, struct exec_funcs *funcs, const char *text,
                                                    uint64_t len, plan_ref *root, uint32_t *stubs)
{
    enum { NAMES = 512, NAME_MAX_BYTES = 64 };
    static char names[NAMES][NAME_MAX_BYTES];
    static uint32_t used;
    static const char *const aggregates[] = {"COUNT", "SUM", "MIN", "MAX", "AVG", "SAMPLE", "GROUP_CONCAT"};
    *stubs = 0;
    for (;;) {
        cn_status status = sparql_test_compile(test, funcs, text, len, root, nullptr);
        if (!sparql_test_function_pending(test, funcs, status) || used == NAMES) return status;
        const char *name = test->base.error.message + 20, *space = strchr(name, ' ');
        size_t name_len = (size_t)(space - name) < NAME_MAX_BYTES - 1 ? (size_t)(space - name) : NAME_MAX_BYTES - 1;
        memcpy(names[used], name, name_len);
        names[used][name_len] = 0;
        struct func_entry entry = {.name = names[used++],
                                   .name_len = (uint32_t)name_len,
                                   .langs = 1u << CN_LANG_SPARQL,
                                   .result_types = UINT32_MAX,
                                   .argc_min = 0,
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

static inline cn_status sparql_test_parse(struct plan_test *test, const char *text, plan_ref *root)
{
    return sparql_test_parse_n(test, text, strlen(text), root, nullptr);
}

/* Whether the tree under root holds a node of kind. Walks with a fixed stack, large enough for test statements. */
static inline bool sparql_test_has_kind(struct plan_test *test, plan_ref root, uint16_t kind)
{
    enum { STACK = 4096 };
    static plan_ref stack[STACK];
    uint32_t depth = 0;
    stack[depth++] = root;
    while (depth > 0) {
        plan_ref ref = stack[--depth];
        struct lang_ast *ast = nullptr;
        if (plan_arena_pin(&test->arena, ref, (void **)&ast) != CN_OK) return false;
        uint16_t node_kind = ast->kind;
        plan_ref children = ast->children;
        plan_arena_unpin(&test->arena, ref);
        if (node_kind == kind) return true;
        uint64_t count = 0;
        if (plan_list_count(&test->arena, children, &count) != CN_OK) return false;
        for (uint64_t i = 0; i < count && depth < STACK; i++)
            if (plan_list_get(&test->arena, children, i, &stack[depth++]) != CN_OK) return false;
    }
    return false;
}

#endif
