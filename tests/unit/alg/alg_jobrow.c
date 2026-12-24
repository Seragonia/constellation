/* The KS_JOB row codec. */
#include "alg_test.h"

static bool same_value(const val_ref *lhs, const val_ref *rhs)
{
    if (lhs->tag != rhs->tag) return false;
    if (lhs->tag == FMT_TAG_NULL) return true;
    return lhs->u.s.len == rhs->u.s.len && memcmp(lhs->u.s.ptr, rhs->u.s.ptr, lhs->u.s.len) == 0;
}

static uint8_t row_bytes[8192];

/* A list of n integers, which may exceed the length of an inline value. */
static val_ref long_list(uint8_t *out, uint32_t cap, const uint64_t *ids, uint32_t n)
{
    static uint8_t items[2048];
    struct alg_test_buf buf = {{alg_test_buf_write}, items, 0, sizeof items};
    for (uint32_t i = 0; i < n; i++) {
        const val_ref item = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)ids[i]};
        CN_ASSERT(val_encode(&item, &buf.base) == CN_OK);
    }
    base_wcursor cur = {out, out + cap};
    CN_ASSERT(base_wr_leb128(&cur, n) && base_wr_leb128(&cur, buf.len) && base_wr_bytes(&cur, items, buf.len));
    return (val_ref){.tag = FMT_TAG_LIST, .u.s = {out, (uint64_t)(cur.p - out)}};
}

CN_TEST(u_job_row_codec)
{
    // 120 ids of 2^40 and more, past an inline value's 1,000 bytes.
    static uint64_t ids[120];
    static uint8_t labels[1400], sources[64];
    for (uint32_t i = 0; i < 120; i++) ids[i] = (1ull << 40) + i;
    struct alg_job_row row = {
        .name = {(const uint8_t *)"pagerank", 8},
        .args = {.labels = long_list(labels, sizeof labels, ids, 120),
                 .types = {.tag = FMT_TAG_NULL},
                 .sources = long_list(sources, sizeof sources, ids, 3),
                 .options = {.tag = FMT_TAG_NULL},
                 .graph = 5,
                 .weight_prop = 6,
                 .seed = 7,
                 .dir = ALG_DIR_BOTH},
        .opts = {.mode = ALG_MODE_STREAM, .resumable = true, .property = 9},
        .status = {.acked = {10, 11},
                   .units_done = 12,
                   .units_total = UINT64_MAX,
                   .rows_hi = 13,
                   .rows_lo = 14,
                   .bytes_read = 15,
                   .bytes_written = 16,
                   .temp_bytes = 17,
                   .state_bytes = 18,
                   .pinned_bytes = 19,
                   .state = ALG_JOB_WAIT_ACK},
        .csn = 20,
        .epoch = 21,
        .def_version = 22,
    };
    CN_CHECK(row.args.labels.u.s.len > FMT_INLINE_VALUE_MAX);
    uint32_t len = 0;
    CN_CHECK(alg_job_row_encode(&row, row_bytes, sizeof row_bytes, &len) == CN_OK);
    struct alg_job_row back;
    CN_CHECK(alg_job_row_decode((cn_slice){row_bytes, len}, &back) == CN_OK);
    CN_CHECK(back.name.len == 8 && memcmp(back.name.ptr, "pagerank", 8) == 0);
    CN_CHECK(same_value(&back.args.labels, &row.args.labels) && same_value(&back.args.types, &row.args.types));
    CN_CHECK(same_value(&back.args.sources, &row.args.sources) && same_value(&back.args.options, &row.args.options));
    CN_CHECK(back.args.graph == 5 && back.args.weight_prop == 6 && back.args.seed == 7 && back.args.dir == 3);
    CN_CHECK(back.opts.mode == ALG_MODE_STREAM && back.opts.resumable && back.opts.property == 9);
    CN_CHECK(memcmp(&back.status, &row.status, sizeof row.status) == 0);
    CN_CHECK(back.csn == 20 && back.epoch == 21 && back.def_version == 22);
    for (uint32_t cut = 0; cut < len; cut++)
        CN_CHECK(alg_job_row_decode((cn_slice){row_bytes, cut}, &back) == CN_ERR_CORRUPT_PAGE);
    row_bytes[0] = ALG_JOB_ROW_VERSION + 1;
    CN_CHECK(alg_job_row_decode((cn_slice){row_bytes, len}, &back) == CN_ERR_CORRUPT_PAGE);
}
