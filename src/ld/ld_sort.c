/* The sorter, used by one pass at a time. A record that does not fit the area makes it spill first, in a loop here. */
#include <string.h>

#include "ld_internal.h"

cn_status ld_key_order(void *ctx, cn_slice a, cn_slice b, int *order)
{
    struct ld_state *st = ctx;
    const uint64_t common = a.len < b.len ? a.len : b.len;
    *order = memcmp(a.ptr, b.ptr, common < LD_KEY_PREFIX ? common : LD_KEY_PREFIX);
    if (*order) return CN_OK;
    if (common <= LD_KEY_PREFIX) {
        *order = a.len < b.len ? -1 : a.len > b.len;
        return CN_OK;
    }
    if (a.len != SORT_PREFIX_MAX || b.len != SORT_PREFIX_MAX) return CN_ERR_CORRUPT_TEMP;
    uint64_t x = base_le64(a.ptr + LD_KEY_PREFIX), y = base_le64(b.ptr + LD_KEY_PREFIX);
    const uint64_t end_x = base_le64(a.ptr + LD_KEY_PREFIX + 8), end_y = base_le64(b.ptr + LD_KEY_PREFIX + 8);
    while (x < end_x && y < end_y) {
        uint8_t left[512], right[512];
        uint64_t n = end_x - x < end_y - y ? end_x - x : end_y - y;
        if (n > sizeof left) n = sizeof left;
        CN_TRY(ld_vec_read(&st->tails, x, n, left));
        CN_TRY(ld_vec_read(&st->tails, y, n, right));
        *order = memcmp(left, right, n);
        if (*order) return CN_OK;
        x += n;
        y += n;
    }
    *order = x < end_x ? 1 : y < end_y ? -1 : 0;
    return CN_OK;
}

static cn_status open_sort(struct ld_state *st, struct sort_spec spec)
{
    struct run_ctx *run = &st->exec->run;
    st->sort_grant = 0;
    st->sort_width = 0;
    // Two slabs for work and output, then one per input, up to 32. Long keys have a separate stream.
    if (st->merge_extra)
        spec.slabs += st->merge_extra;
    else if (!spec.long_keys && mem_grant_grow(run->runtime, run->account, 32 + 2 - spec.slabs)) {
        st->sort_grant = 32 + 2 - spec.slabs;
        spec.slabs = 32 + 2;
    }
    // Reserve the run area once. Growth that the sorter itself requested stays granted after a flush, but only the
    // original budget can be reused.
    if (st->readers[0].open && st->packed[st->readers[0].stream]) {
        for (uint32_t n = 3 * SORT_RUN_SLABS_MAX - st->merge_extra; n >= 16; n /= 2) {
            if (!mem_grant_grow(run->runtime, run->account, n)) continue;
            spec.slabs += n;
            st->sort_grant += n;
            break;
        }
    }
    const cn_status status = sort_open(&st->sorter, run, &spec);
    if (status != CN_OK) {
        if (st->sort_grant) (void)mem_grant_shrink(run->runtime, run->account, st->sort_grant);
        return status;
    }
    st->sorter_open = true;
    return CN_OK;
}

cn_status ld_key_sort_open(struct ld_state *st)
{
    const struct sort_spec spec = {.slabs = SORT_SLABS_LONG_MIN,
                                   .prefix_len = SORT_PREFIX_MAX,
                                   .limit = UINT64_MAX,
                                   .compare = ld_key_order,
                                   .compare_ctx = st};
    return open_sort(st, spec);
}

cn_status ld_sort_open(struct ld_state *st, uint32_t prefix_len)
{
    const bool long_keys = prefix_len > SORT_PREFIX_MAX;
    const struct sort_spec spec = {.slabs = long_keys ? SORT_SLABS_LONG_MIN : SORT_SLABS_MIN,
                                   .prefix_len = long_keys ? SORT_PREFIX_MAX : prefix_len,
                                   .long_keys = long_keys,
                                   .limit = UINT64_MAX};
    return open_sort(st, spec);
}

cn_status ld_sort_add(struct ld_state *st, const uint8_t *key, uint32_t key_len, uint64_t seq, const uint8_t *payload,
                      uint32_t payload_len)
{
    CN_ASSERT((uint64_t)key_len + payload_len + 16 <= SORT_RECORD_MAX);
    bool stored = false;
    CN_TRY(sort_add(&st->sorter, key, key_len, seq, payload, payload_len, &stored));
    while (!stored) {
        bool done = false;
        do {
            CN_TRY(sort_spill_step(&st->sorter, &done));
        } while (!done);
        CN_TRY(sort_add(&st->sorter, key, key_len, seq, payload, payload_len, &stored));
    }
    return CN_OK;
}

cn_status ld_sort_finish(struct ld_state *st)
{
    bool ready = false;
    while (!ready) CN_TRY(sort_finish_step(&st->sorter, &ready));
    return CN_OK;
}

cn_status ld_sort_next(struct ld_state *st, cn_slice *key, cn_slice *payload, bool *eof)
{
    const cn_status status = sort_next(&st->sorter, key, payload);
    *eof = status == CN_EOF;
    return *eof ? CN_OK : status;
}

void ld_sort_close(struct ld_state *st)
{
    struct run_ctx *run = &st->exec->run;
    if (st->radix) {
        ld_radix_close(st);
        return;
    }
    uint32_t extra = st->sort_grant + sort_growth(&st->sorter);
    sort_close(&st->sorter);
    if (extra) (void)mem_grant_shrink(run->runtime, run->account, extra);
    st->sorter_open = false;
}
