/* libFuzzer: an fts query parsed whole and in uneven pieces gives the same events, or the same error at the same
 * position. Nesting deeper than the stack holds fails with the stack's error. */
#include "fts_internal.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

enum : uint32_t { STACK_WORDS = 64 };

struct run {
    uint64_t words[STACK_WORDS];
    uint32_t depth;
    uint64_t hash;
};

static void mix(struct run *r, uint64_t value)
{
    r->hash = (r->hash ^ value) * 0x100000001B3ull;
}

static cn_status push(void *ctx, uint64_t word)
{
    struct run *r = ctx;
    if (r->depth == STACK_WORDS) return CN_ERR_MEMORY_LIMIT;
    r->words[r->depth++] = word;
    return CN_OK;
}

static cn_status pop(void *ctx, uint64_t *word)
{
    struct run *r = ctx;
    CN_ASSERT(r->depth > 0);
    *word = r->words[--r->depth];
    return CN_OK;
}

/* Byte pieces are hashed as one stream, so that the split cannot show. */
static cn_status emit(void *ctx, const struct fts_expr_event *event)
{
    struct run *r = ctx;
    if (event->kind == FTS_EXPR_TERM_BYTES) {
        CN_ASSERT(event->bytes.len > 0);
        for (size_t i = 0; i < event->bytes.len; i++) mix(r, event->bytes.ptr[i]);
        return CN_OK;
    }
    mix(r, 0x100u | event->kind);
    mix(r, event->flags);
    mix(r, event->number);
    mix(r, event->count);
    mix(r, event->position);
    return CN_OK;
}

static cn_status parse(const uint8_t *data, size_t size, uint32_t piece, struct run *r, struct base_error *err)
{
    *r = (struct run){.hash = 0xCBF29CE484222325ull};
    struct fts_expr parser;
    fts_expr_init(&parser, &(struct fts_expr_stack){push, pop, r}, emit, r);
    size_t at = 0;
    cn_status status = CN_OK;
    do {
        size_t take = piece == 0 || size - at < piece ? size - at : piece;
        status = fts_expr_feed(&parser, (cn_slice){data + at, take}, at + take == size, err);
        at += take;
        piece = piece == 0 ? 0 : 1 + piece * 7 % 13;
    } while (status == CN_OK && at < size);
    return status;
}

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static struct run whole, split;
    struct base_error whole_err, split_err;
    cn_status a = parse(data, size, 0, &whole, &whole_err);
    cn_status b = parse(data, size, 1 + (size > 0 ? data[0] % 5 : 0), &split, &split_err);
    // Before an error, a split run may have passed on term bytes that a whole run had not, so the events must match
    // only on success.
    CN_ASSERT(a == b && (a != CN_OK || whole.hash == split.hash));
    CN_ASSERT(a != CN_ERR_SYNTAX || whole_err.position == split_err.position);
    CN_ASSERT(a != CN_ERR_SYNTAX || whole_err.position <= size);
    CN_ASSERT(a != CN_OK || whole.depth == 0);
    return 0;
}
