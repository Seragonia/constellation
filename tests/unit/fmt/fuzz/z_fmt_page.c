/* libFuzzer: page check after resealing, then the cells, summaries and space-map header a page body holds. */
#include "fmt.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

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
    if (fmt_page_check(page, FMT_PAGE_SIZE, SEED, &hdr, &err) != CN_OK) CN_ASSERT(err.message[0] != 0);
    base_cursor body = {page + FMT_PAGE_HDR_BYTES, page + (size < sizeof page ? size : sizeof page)};
    if (body.p > body.end) return 0;
    struct fmt_sm_leaf_hdr leaf_hdr;
    (void)fmt_sm_leaf_hdr_decode(&(base_cursor){body.p, body.end}, &leaf_hdr);
    struct fmt_inner_cell inner;
    struct fmt_leaf_cell leaf;
    struct fmt_summary summary;
    base_cursor cells = body;
    while (fmt_inner_cell_decode(&cells, &inner)) {
        base_cursor sum = {inner.summary.ptr, inner.summary.ptr + inner.summary.len};
        (void)fmt_summary_decode(&sum, &summary);
    }
    cells = body;
    while (fmt_leaf_cell_decode(&cells, &leaf)) CN_ASSERT(!leaf.value_is_lob || leaf.value.len >= 32);
    return 0;
}
