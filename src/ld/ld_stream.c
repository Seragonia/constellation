/* The load's streams and their readers. KEYS and NODES are rewindable; the others are read once, in order. A synthetic
 * load's relationship streams (ld.h) are generated: a read gives the next generated record, a write is checked against
 * it, and nothing goes to temp. */
#include <string.h>

#include "ld_internal.h"

cn_status ld_stream_open(struct ld_state *st, uint32_t which)
{
    if (ld_synthetic_stream(st, which)) {
        st->synth_put[which == LD_S_IN ? 0 : 1] = 0;
        return CN_OK;
    }
    const enum tmp_mode mode = which == LD_S_NODES || which == LD_S_KEYS || which == LD_S_END2_SORTED || which == LD_S_NAMES ||
                                       which == LD_S_REJ_TEXT
                                   ? TMP_REWINDABLE
                                   : TMP_FORWARD;
    CN_TRY(tmp_stream_create(&st->exec->run, mode, &st->streams[which]));
    st->stream_open[which] = true;
    return CN_OK;
}

cn_status ld_stream_put(struct ld_state *st, uint32_t which, const uint8_t *bytes, uint32_t n)
{
    return tmp_stream_append(&st->streams[which], (cn_slice){bytes, n});
}

cn_status ld_stream_seal(struct ld_state *st, uint32_t which)
{
    if (ld_synthetic_stream(st, which))
        return st->synth_put[which == LD_S_IN ? 0 : 1] == st->n_rels ? CN_OK : CN_ERR_INTERNAL;
    return tmp_stream_seal(&st->streams[which]);
}

cn_status ld_reader_open(struct ld_state *st, uint32_t reader, uint32_t which)
{
    if (ld_synthetic_stream(st, which))
        st->synth_read[reader] = 0;
    else
        CN_TRY(tmp_reader_open(&st->streams[which], &st->readers[reader].reader));
    st->readers[reader].open = true;
    st->readers[reader].stream = (uint8_t)which;
    return CN_OK;
}

void ld_reader_close(struct ld_state *st, uint32_t reader)
{
    if (!st->readers[reader].open)
        return;
    if (!ld_synthetic_stream(st, st->readers[reader].stream))
        tmp_reader_close(&st->readers[reader].reader);
    st->readers[reader].open = false;
}

cn_status ld_reader_rewind(struct ld_state *st, uint32_t reader)
{
    return tmp_stream_rewind(&st->readers[reader].reader);
}

cn_status ld_read(struct ld_state *st, uint32_t reader, uint8_t *dst, uint32_t n)
{
    uint32_t got = 0;
    while (got < n) {
        uint32_t k = 0;
        const cn_status status = tmp_stream_read(&st->readers[reader].reader, dst + got, n - got, &k);
        if (status == CN_EOF && k == 0)
            return got == 0 ? CN_EOF : CN_ERR_CORRUPT_TEMP;
        CN_TRY(status == CN_EOF ? CN_OK : status);
        got += k;
    }
    return CN_OK;
}

cn_status ld_read_var(struct ld_state *st, uint32_t reader, uint8_t *key, uint32_t *key_len, uint8_t *payload,
                      uint32_t *payload_len, uint32_t key_cap, uint32_t payload_cap)
{
    const uint8_t which = st->readers[reader].stream;
    if (ld_synthetic_stream(st, which)) {
        if (st->synth_read[reader] == st->n_rels)
            return CN_EOF;
        *key_len = ld_synthetic_record(st, which, st->synth_read[reader]++, key);
        *payload_len = 0;
        return CN_OK;
    }
    uint8_t head[4];
    CN_TRY(ld_read(st, reader, head, 4));
    *key_len = get_u32le(head);
    if (*key_len > key_cap)
        return CN_ERR_CORRUPT_TEMP;
    CN_TRY(ld_read(st, reader, key, *key_len));
    CN_TRY(ld_read(st, reader, head, 4));
    *payload_len = get_u32le(head);
    if (*payload_len > payload_cap)
        return CN_ERR_CORRUPT_TEMP;
    return ld_read(st, reader, payload, *payload_len);
}

cn_status ld_put_var(struct ld_state *st, uint32_t which, const uint8_t *key, uint32_t key_len, const uint8_t *payload,
                     uint32_t payload_len)
{
    if (ld_synthetic_stream(st, which)) {
        uint8_t want[32];
        uint64_t *at = &st->synth_put[which == LD_S_IN ? 0 : 1];
        const uint32_t want_len = ld_synthetic_record(st, which, (*at)++, want);
        return key_len == want_len && payload_len == 0 && memcmp(key, want, want_len) == 0 ? CN_OK : CN_ERR_INTERNAL;
    }
    uint8_t head[4];
    put_u32le(head, key_len);
    CN_TRY(ld_stream_put(st, which, head, 4));
    CN_TRY(ld_stream_put(st, which, key, key_len));
    put_u32le(head, payload_len);
    CN_TRY(ld_stream_put(st, which, head, 4));
    return ld_stream_put(st, which, payload, payload_len);
}

void ld_stream_drop(struct ld_state *st, uint32_t which)
{
    if (ld_synthetic_stream(st, which))
        return;
    tmp_stream_drop(&st->streams[which]);
    st->stream_open[which] = false;
}
