/* RFC 3986 reference resolution over sources. */
#include "cn_test.h"

#include "base.h"

struct stack {
    struct base_iri_piece pieces[64];
    uint32_t n;
};

static cn_status push(void *ctx, const struct base_iri_piece *piece)
{
    struct stack *stack = ctx;
    if (stack->n == 64) return CN_ERR_INTERNAL;
    stack->pieces[stack->n++] = *piece;
    return CN_OK;
}

static cn_status pop(void *ctx, struct base_iri_piece *piece)
{
    struct stack *stack = ctx;
    if (stack->n == 0) return CN_ERR_INTERNAL;
    *piece = stack->pieces[--stack->n];
    return CN_OK;
}

/* A source that gives one byte per read, so every scan crosses its window. */
static cn_status byte_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    *n = off < src->len && cap > 0 ? 1 : 0;
    if (*n == 1) *dst = ((const uint8_t *)src->ctx)[off];
    return CN_OK;
}

static bool resolves(const char *base_text, const char *ref_text, const char *want)
{
    const struct base_src ref = {strlen(ref_text), byte_read, (void *)ref_text};
    const struct base_src base = {strlen(base_text), byte_read, (void *)base_text};
    struct stack stack = {0};
    const struct base_iri_stack out = {push, pop, &stack};
    uint64_t len = 0;
    if (base_iri_resolve(&ref, &base, &out, &len) != CN_OK) return false;
    char got[256];
    uint64_t at = 0;
    for (uint32_t i = 0; i < stack.n; i++) {
        const struct base_iri_piece *piece = &stack.pieces[i];
        const char *from = piece->from == BASE_IRI_REF ? ref_text : piece->from == BASE_IRI_BASE ? base_text : "/";
        memcpy(got + at, from + piece->start, piece->end - piece->start);
        at += piece->end - piece->start;
    }
    got[at] = '\0';
    return at == len && strcmp(got, want) == 0;
}

CN_TEST(u_base_iri_resolve)
{
    static const char *const cases[][2] = {
        // RFC 3986 5.4.1 and 5.4.2.
        {"g:h", "g:h"},
        {"g", "http://a/b/c/g"},
        {"./g", "http://a/b/c/g"},
        {"g/", "http://a/b/c/g/"},
        {"/g", "http://a/g"},
        {"//g", "http://g"},
        {"?y", "http://a/b/c/d;p?y"},
        {"g?y", "http://a/b/c/g?y"},
        {"#s", "http://a/b/c/d;p?q#s"},
        {"g#s", "http://a/b/c/g#s"},
        {"g?y#s", "http://a/b/c/g?y#s"},
        {";x", "http://a/b/c/;x"},
        {"g;x", "http://a/b/c/g;x"},
        {"g;x?y#s", "http://a/b/c/g;x?y#s"},
        {"", "http://a/b/c/d;p?q"},
        {".", "http://a/b/c/"},
        {"./", "http://a/b/c/"},
        {"..", "http://a/b/"},
        {"../", "http://a/b/"},
        {"../g", "http://a/b/g"},
        {"../..", "http://a/"},
        {"../../", "http://a/"},
        {"../../g", "http://a/g"},
        {"../../../g", "http://a/g"},
        {"../../../../g", "http://a/g"},
        {"/./g", "http://a/g"},
        {"/../g", "http://a/g"},
        {"g.", "http://a/b/c/g."},
        {".g", "http://a/b/c/.g"},
        {"g..", "http://a/b/c/g.."},
        {"..g", "http://a/b/c/..g"},
        {"./../g", "http://a/b/g"},
        {"./g/.", "http://a/b/c/g/"},
        {"g/./h", "http://a/b/c/g/h"},
        {"g/../h", "http://a/b/c/h"},
        {"g;x=1/./y", "http://a/b/c/g;x=1/y"},
        {"g;x=1/../y", "http://a/b/c/y"},
        {"g?y/./x", "http://a/b/c/g?y/./x"},
        {"g?y/../x", "http://a/b/c/g?y/../x"},
        {"g#s/./x", "http://a/b/c/g#s/./x"},
        {"g#s/../x", "http://a/b/c/g#s/../x"},
        {"http:g", "http:g"},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        CN_CHECK(resolves("http://a/b/c/d;p?q", cases[i][0], cases[i][1]));
    // A merge whose dropped segment began in the base and ends in the reference.
    CN_CHECK(resolves("http://a/b/c", "../x", "http://a/x"));
    CN_CHECK(resolves("http://a", "g", "http://a/g"));
    CN_CHECK(resolves("http://a/b/c/d;p?q", "http://x/./y/../z", "http://x/z"));
}
