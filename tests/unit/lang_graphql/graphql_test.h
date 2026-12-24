/* Helpers for the GraphQL front-end tests: an arena over the tmp test space, a whole parse in bounded turns, and the
 * document tree as text. */
#ifndef CN_GRAPHQL_TEST_H
#define CN_GRAPHQL_TEST_H

#include "gql_internal.h"
#include "plan_test.h"

#include <string.h>

struct gql_test {
    struct plan_test *test;
    struct lang_scanner scanner;
    struct lang_parser lp;
    struct gql_parser parser;
    uint32_t turns;
};

/* Parses text with at most max_tokens steps per turn. The scanner stays open for tree queries until gql_test_end. */
static inline cn_status gql_test_parse_n(struct gql_test *gql, struct plan_test *test, const char *text, uint64_t len,
                                         uint32_t max_tokens)
{
    static cn_slice bytes;
    static struct base_src src;
    bytes = (cn_slice){(const uint8_t *)text, len};
    src = base_src_slice(&bytes);
    memset(gql, 0, sizeof *gql);
    gql->test = test;
    lang_scan_open(&gql->scanner, &test->base.ctx, &test->arena, &src, &gql_scan_table);
    lang_parser_open(&gql->lp, &gql->scanner, &test->arena);
    cn_status status = gql_parse_open(&gql->parser, &gql->lp, &test->arena);
    bool done = false;
    while (status == CN_OK && !done) {
        status = gql_parse_turn(&gql->parser, max_tokens, &done);
        plan_arena_unpin_all(&test->arena);
        gql->turns++;
        if (status == LANG_YIELD) status = CN_OK;
    }
    return status;
}

static inline cn_status gql_test_parse(struct gql_test *gql, struct plan_test *test, const char *text)
{
    return gql_test_parse_n(gql, test, text, strlen(text), 256);
}

static inline void gql_test_end(struct gql_test *gql)
{
    lang_parser_close(&gql->lp);
    lang_scan_close(&gql->scanner);
}

static const char *const gql_test_kind_names[] = {
    "?",
    "Document",
    "Operation",
    "VariableDefinition",
    "SelectionSet",
    "Field",
    "Argument",
    "FragmentSpread",
    "InlineFragment",
    "FragmentDefinition",
    "Directive",
    "NamedType",
    "ListType",
    "Variable",
    "Int",
    "Float",
    "String",
    "Boolean",
    "Null",
    "Enum",
    "List",
    "Object",
    "ObjectField",
    "Bound",
    "Schema",
    "RootOperation",
    "Scalar",
    "ObjectType",
    "Interface",
    "Union",
    "EnumType",
    "Input",
    "FieldDefinition",
    "InputValue",
    "EnumValue",
    "DirectiveDefinition",
    "Location",
};

static inline void gql_test_span(struct gql_test *gql, struct gql_span span, char *out, size_t *at, size_t cap)
{
    uint8_t bytes[64];
    uint64_t len = 0;
    if (gql_span_text(&gql->scanner, span, bytes, sizeof bytes, &len) != CN_OK) len = 0;
    int n = snprintf(out + *at, cap - *at, "%.*s", (int)(len < sizeof bytes ? len : sizeof bytes), (char *)bytes);
    if (n > 0) *at += (size_t)n;
}

/* The tree below the document as Kind:name[alias](children), with the flags as !nonnull, ext, desc. Walks through the
 * parent links, without recursion. */
static inline bool gql_test_tree(struct gql_test *gql, char *out, size_t cap)
{
    struct plan_arena *arena = &gql->test->arena;
    struct gql_node doc, node;
    size_t at = 0;
    out[0] = 0;
    if (gql_node_get(arena, gql->parser.doc, &doc) != CN_OK) return false;
    plan_ref ref = doc.first;
    while (ref != 0) {
        if (gql_node_get(arena, ref, &node) != CN_OK || at + 128 > cap) return false;
        at += (size_t)snprintf(out + at, cap - at, "%s%s", at > 0 && out[at - 1] != '(' ? " " : "",
                               gql_test_kind_names[node.kind]);
        if (node.name.len != 0) {
            out[at++] = ':';
            gql_test_span(gql, node.name, out, &at, cap);
        }
        if (node.kind == GQL_FIELD && node.aux.len != 0) {
            out[at++] = '[';
            gql_test_span(gql, node.aux, out, &at, cap);
            out[at++] = ']';
        }
        if (node.flags & GQL_F_NON_NULL) out[at++] = '!';
        if (node.flags & GQL_F_EXTENSION) at += (size_t)snprintf(out + at, cap - at, "+ext");
        if (node.flags & GQL_F_DESCRIBED) at += (size_t)snprintf(out + at, cap - at, "+desc");
        if (node.first != 0) {
            out[at++] = '(';
            ref = node.first;
            continue;
        }
        // Climb until a node has a next sibling, closing each finished parent.
        while (node.next == 0 && node.parent != gql->parser.doc && node.parent != 0) {
            out[at++] = ')';
            if (gql_node_get(arena, node.parent, &node) != CN_OK) return false;
        }
        ref = node.next;
    }
    out[at] = 0;
    return true;
}

#endif
