/* libFuzzer: the page check after resealing, then the cells, summaries and space-map header that a page body holds.
 * Each structure that decodes must encode back to its bytes. */
#include "fmt.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static uint8_t again[FMT_PAGE_SIZE];

static base_wcursor fresh(void)
{
    return (base_wcursor){again, again + sizeof again};
}

/* The encoder that wrote into again up to out gave exactly the len bytes that were decoded from bytes. */
static bool wrote(base_wcursor out, const uint8_t *bytes, size_t len)
{
    return (size_t)(out.p - again) == len && memcmp(again, bytes, len) == 0;
}

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    enum : uint32_t { SEED = 0x5EED };
    static uint8_t page[FMT_PAGE_SIZE];
    memset(page, 0, sizeof page);
    memcpy(page, data, size < sizeof page ? size : sizeof page);
    if (size > 0 && (data[0] & 1) != 0) fmt_page_seal(page, FMT_PAGE_SIZE, SEED);
    struct fmt_page_hdr hdr;
    struct base_error err;
    base_wcursor out = fresh();
    if (fmt_page_check(page, FMT_PAGE_SIZE, SEED, &hdr, &err) == CN_OK)
        CN_ASSERT(fmt_page_hdr_encode(&hdr, &out) && wrote(out, page, FMT_PAGE_HDR_BYTES));
    else
        CN_ASSERT(err.message[0] != 0);
    base_cursor body = {page + FMT_PAGE_HDR_BYTES, page + (size < sizeof page ? size : sizeof page)};
    if (body.p > body.end) return 0;
    struct fmt_sm_leaf_hdr leaf_hdr;
    base_cursor sm_body = body;
    out = fresh();
    if (fmt_sm_leaf_hdr_decode(&sm_body, &leaf_hdr))
        CN_ASSERT(fmt_sm_leaf_hdr_encode(&leaf_hdr, &out) && wrote(out, body.p, (size_t)(sm_body.p - body.p)));
    struct fmt_inner_cell inner;
    struct fmt_leaf_cell leaf;
    struct fmt_summary summary;
    base_cursor cells = body;
    for (const uint8_t *start = cells.p; fmt_inner_cell_decode(&cells, &inner); start = cells.p) {
        out = fresh();
        CN_ASSERT(fmt_inner_cell_encode(&inner, &out) && wrote(out, start, (size_t)(cells.p - start)));
        base_cursor sum = {inner.summary.ptr, inner.summary.ptr + inner.summary.len};
        out = fresh();
        // An unknown summary kind decodes as its kind byte alone and is never written.
        if (fmt_summary_decode(&sum, &summary) && summary.kind <= FMT_SUMMARY_SIGNATURE)
            CN_ASSERT(fmt_summary_encode(&summary, &out) &&
                      wrote(out, inner.summary.ptr, (size_t)(sum.p - inner.summary.ptr)));
    }
    cells = body;
    for (const uint8_t *start = cells.p; fmt_leaf_cell_decode(&cells, &leaf); start = cells.p) {
        out = fresh();
        CN_ASSERT(fmt_leaf_cell_encode(&leaf, &out) && wrote(out, start, (size_t)(cells.p - start)));
    }
    return 0;
}
