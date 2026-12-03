/* The sorter of one pass at a time: a record that does not fit the area spills first, looped here. */
#include "ld_internal.h"

cn_status ld_sort_open(struct ld_state *st, uint32_t prefix_len)
{
    // Keys longer than the prefix are kept whole in the sorter's key stream.
    const struct sort_spec spec = {.slabs = SORT_SLABS_LONG_MIN,
                                   .prefix_len = prefix_len < SORT_PREFIX_MAX ? prefix_len : SORT_PREFIX_MAX,
                                   .long_keys = true,
                                   .limit = UINT64_MAX};
    CN_TRY(sort_open(&st->sorter, &st->exec->run, &spec));
    st->sorter_open = true;
    return CN_OK;
}

cn_status ld_sort_add(struct ld_state *st, const uint8_t *key, uint32_t key_len, uint64_t seq, const uint8_t *payload,
                      uint32_t payload_len)
{
    // shortcut: the sorter's record contract: key, payload and sequence together in SORT_RECORD_MAX.
    if ((uint64_t)key_len + payload_len + 16 > SORT_RECORD_MAX)
        return ld_fail(st, CN_ERR_UNSUPPORTED, "a sort record above the sorter's record limit is not available yet");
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
    while (!ready)
        CN_TRY(sort_finish_step(&st->sorter, &ready));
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
    sort_close(&st->sorter);
    st->sorter_open = false;
}
