/* Helpers for the openCypher front-end tests: a whole parse in bounded turns over the plan test arena, and tree
 * queries. */
#ifndef CN_CYPHER_TEST_H
#define CN_CYPHER_TEST_H

#include "opencypher_internal.h"
#include "plan_test.h"

#include <stdlib.h>
#include <string.h>

/* Parses text. *root is the query node on success, and *turns the number of turns it took. */
static inline cn_status cypher_test_parse_n(struct plan_test *test, const char *text, uint64_t len, plan_ref *root,
                                            uint32_t *turns)
{
    cn_slice bytes = {(const uint8_t *)text, len};
    struct base_src src = base_src_slice(&bytes);
    static struct lang_scanner scanner; // larger than a test frame may be; tests parse on one worker
    static struct lang_parser parser;
    static struct cy_state state;
    static const struct lang_scan_table table = CY_SCAN_TABLE;
    lang_scan_open(&scanner, &test->base.ctx, &test->arena, &src, &table);
    lang_parser_open(&parser, &scanner, &test->arena);
    state = (struct cy_state){0};
    cn_status status = CN_OK;
    bool done = false;
    uint32_t count = 0;
    do {
        parser.budget = 256; // small turns, so every test resumes often
        status = cy_parse_step(&parser, &state, root, &done);
        plan_arena_unpin_all(&test->arena);
        count++;
    } while (status == LANG_YIELD);
    if (status == CN_OK && !done) status = CN_ERR_SYNTAX;
    if (status != CN_OK) *root = 0;
    if (turns != nullptr) *turns = count;
    lang_parser_close(&parser);
    lang_scan_close(&scanner);
    return status;
}

static inline cn_status cypher_test_parse(struct plan_test *test, const char *text, plan_ref *root)
{
    return cypher_test_parse_n(test, text, strlen(text), root, nullptr);
}

/* The number of nodes of kind (and of oper, unless oper is 0) in the tree under root. The fixed stack is large enough
 * for tests. */
static inline uint32_t cypher_test_count(struct plan_test *test, plan_ref root, uint16_t kind, uint16_t oper)
{
    enum { STACK = 4096 };
    static plan_ref stack[STACK];
    uint32_t depth = 0, found = 0;
    stack[depth++] = root;
    while (depth > 0) {
        plan_ref ref = stack[--depth];
        if (ref == 0) continue;
        struct lang_ast *pinned = nullptr;
        if (plan_arena_pin(&test->arena, ref, (void **)&pinned) != CN_OK) return 0;
        struct lang_ast node = *pinned;
        plan_arena_unpin(&test->arena, ref);
        if (node.kind == kind && (oper == 0 || node.op == oper)) found++;
        uint64_t count = 0;
        if (plan_list_count(&test->arena, node.children, &count) != CN_OK) return 0;
        for (uint64_t i = 0; i < count && depth < STACK; i++)
            if (plan_list_get(&test->arena, node.children, i, &stack[depth++]) != CN_OK) return 0;
    }
    return found;
}

/* The node at a dot-separated child index path below root, like "0.1.2", or 0 for an empty slot. False when a step
 * leaves the tree. */
static inline bool cypher_test_at(struct plan_test *test, plan_ref root, const char *path, plan_ref *out,
                                  struct lang_ast *node)
{
    plan_ref ref = root;
    const char *next = path;
    *node = (struct lang_ast){0};
    while (*next != 0) {
        char *end = nullptr;
        uint64_t index = strtoull(next, &end, 10);
        struct lang_ast *pinned = nullptr;
        uint64_t count = 0;
        if (ref == 0 || end == next || plan_arena_pin(&test->arena, ref, (void **)&pinned) != CN_OK) return false;
        plan_ref children = pinned->children;
        plan_arena_unpin(&test->arena, ref);
        if (plan_list_count(&test->arena, children, &count) != CN_OK || index >= count) return false;
        if (plan_list_get(&test->arena, children, index, &ref) != CN_OK) return false;
        next = *end == '.' ? end + 1 : end;
    }
    *out = ref;
    if (ref == 0) return true;
    struct lang_ast *pinned = nullptr;
    if (plan_arena_pin(&test->arena, ref, (void **)&pinned) != CN_OK) return false;
    *node = *pinned;
    plan_arena_unpin(&test->arena, ref);
    return true;
}

/* Resolves the corpus escapes \\ \n \r \t in place and returns the new length. */
static inline size_t cypher_test_unescape(char *text)
{
    size_t out = 0;
    for (size_t pos = 0; text[pos] != 0; pos++) {
        char chr = text[pos];
        if (chr == '\\' && text[pos + 1] != 0) {
            switch (text[++pos]) {
            case 'n': chr = '\n'; break;
            case 'r': chr = '\r'; break;
            case 't': chr = '\t'; break;
            default: chr = text[pos]; break;
            }
        }
        text[out++] = chr;
    }
    text[out] = 0;
    return out;
}

/* Splits a corpus line "kind TAB name TAB text TAB error" in place. False for a malformed line. */
static inline bool cypher_test_split(char *line, const char **kind, const char **name, char **text, const char **error)
{
    char *field[4] = {line};
    for (int i = 1; i < 4; i++) {
        char *tab = strchr(field[i - 1], '\t');
        if (tab == nullptr) return false;
        *tab = 0;
        field[i] = tab + 1;
    }
    for (char *end = field[3]; *end != 0; end++)
        if (*end == '\r' || *end == '\n') *end = 0;
    *kind = field[0];
    *name = field[1];
    *text = field[2];
    *error = field[3];
    return true;
}

#endif
