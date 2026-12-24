/* Record reads from runs, and the pipeline that every output passes through: unique, combine, limit, then the sink. The
 * sink is a run stream or, for the final output, the slices that sort_next returns. */
#include "sort_internal.h"

#include <string.h>

cn_status sort_read_exact(struct sort_state *sst, struct tmp_reader *reader, uint8_t *dst, uint32_t n)
{
    uint32_t got = 0;
    while (got < n) {
        uint32_t key_x = 0;
        cn_status status = tmp_stream_read(reader, dst + got, n - got, &key_x);
        if (status == CN_EOF) {
            base_error_set(sort_err_sink(sst), CN_ERR_CORRUPT_TEMP, 0, "sort run ends before its records");
            return sort_fail(sst, CN_ERR_CORRUPT_TEMP);
        }
        if (status != CN_OK) return sort_fail(sst, status);
        got += key_x;
    }
    return CN_OK;
}

/* Reads one record head from a run: key_len, payload_len, seq, key. The payload stays unread in the reader. */
cn_status sort_read_head(struct sort_state *sst, struct tmp_reader *reader, uint32_t *key_len, uint32_t *payload_len,
                         uint64_t *seq, uint8_t *key)
{
    cn_slice view = tmp_reader_view(reader);
    if (view.len >= SORT_HEADER_MAX) {
        base_cursor cur = {view.ptr, view.ptr + view.len};
        uint16_t k = 0, p = 0;
        if (base_rd_u16le(&cur, &k) && base_rd_u16le(&cur, &p) && base_rd_leb128(&cur, seq) &&
            sort_shape_ok(sst, k, p) && (size_t)(cur.end - cur.p) >= k) {
            memcpy(key, cur.p, k);
            *key_len = k;
            *payload_len = p;
            reader->pos += (uint64_t)(cur.p - view.ptr) + k;
            return CN_OK;
        }
    }
    uint8_t head[4];
    CN_TRY(sort_read_exact(sst, reader, head, 4));
    uint16_t key_x = 0, pos = 0;
    base_cursor hdr_cur = {head, head + 4};
    bool ok = base_rd_u16le(&hdr_cur, &key_x) && base_rd_u16le(&hdr_cur, &pos);
    CN_ASSERT(ok);
    uint8_t leb[10];
    uint32_t n = 0;
    do {
        if (n == sizeof(leb)) break;
        CN_TRY(sort_read_exact(sst, reader, &leb[n], 1));
    } while (leb[n++] >= 0x80);
    base_cursor seq_cur = {leb, leb + n};
    uint64_t value = 0;
    if (!base_rd_leb128(&seq_cur, &value) || seq_cur.p != seq_cur.end) {
        base_error_set(sort_err_sink(sst), CN_ERR_CORRUPT_TEMP, 0, "sort run record has a bad seq");
        return sort_fail(sst, CN_ERR_CORRUPT_TEMP);
    }
    if (!sort_shape_ok(sst, key_x, pos)) {
        base_error_set(sort_err_sink(sst), CN_ERR_CORRUPT_TEMP, 0, "sort run record has a bad key or payload length");
        return sort_fail(sst, CN_ERR_CORRUPT_TEMP);
    }
    CN_TRY(sort_read_exact(sst, reader, key, key_x));
    *key_len = key_x;
    *payload_len = pos;
    *seq = value;
    return CN_OK;
}

/* Reads and discards a payload that no output takes. */
static cn_status sort_drain(struct sort_state *sst, struct sort_src src)
{
    if (src.reader == nullptr) return CN_OK;
    uint32_t left = src.len;
    while (left > 0) {
        uint32_t chunk = left < SORT_CHUNK ? left : SORT_CHUNK;
        CN_TRY(sort_read_exact(sst, src.reader, sort_work_of(sst)->tail_a, chunk));
        left -= chunk;
    }
    return CN_OK;
}

/* Copies a payload into dst; the payload is in memory or is read from the reader. */
static cn_status sort_payload_copy(struct sort_state *sst, struct sort_src src, uint8_t *dst)
{
    if (src.reader == nullptr) {
        if (src.len > 0) memcpy(dst, src.mem, src.len);
        return CN_OK;
    }
    return sort_read_exact(sst, src.reader, dst, src.len);
}

/* Equality of two stored user keys: the same length and bytes, and for long keys the same key stream bytes. */
static cn_status sort_keys_equal(struct sort_state *sst, const uint8_t *key_a, uint32_t a_len, const uint8_t *key_b,
                                 uint32_t b_len, bool *equal)
{
    *equal = false;
    if (a_len != b_len) return CN_OK;
    uint32_t common = a_len < sst->spec.prefix_len ? a_len : sst->spec.prefix_len;
    if (memcmp(key_a, key_b, common) != 0) return CN_OK;
    if (a_len <= sst->spec.prefix_len) {
        *equal = true;
        return CN_OK;
    }
    int ord = sort_tail_order(sst, key_a, key_b);
    if (sst->error != CN_OK) return sst->error;
    *equal = ord == 0;
    return CN_OK;
}

/* The sink: a record to out, or the final output. limit caps the number of records that one output keeps. */
static cn_status sort_emit(struct sort_state *sst, struct tmp_stream *out, const uint8_t *key, uint32_t key_len,
                           uint64_t seq, struct sort_src src)
{
    if (sst->emitted >= sst->spec.limit) return sort_drain(sst, src);
    sst->emitted++;
    if (out == nullptr) {
        if (src.mem && !sst->spec.combine && key_len <= sst->spec.prefix_len && src.mem == key + key_len) {
            sort_work_of(sst)->view = key;
            sst->out_key_len = key_len;
            sst->out_payload_len = src.len;
            sst->has_out = true;
            return CN_OK;
        }
        /* The final output holds the whole key, then the payload, in the output slab: key and payload fit one record.
         */
        uint8_t *slab = (uint8_t *)sst->out_slab.ptr;
        uint32_t full = key_len;
        if (key_len > sst->spec.prefix_len) {
            full = sort_ref_length(key + sst->spec.prefix_len);
            CN_TRY(sort_keys_read(sst, sort_ref_offset(key + sst->spec.prefix_len), slab, full));
        } else {
            memcpy(slab, key, key_len);
        }
        CN_TRY(sort_payload_copy(sst, src, slab + full));
        sst->out_key_len = full;
        sst->out_payload_len = src.len;
        sst->has_out = true;
        return CN_OK;
    }
    uint8_t header[SORT_HEADER_MAX];
    uint32_t n = sort_header_put(header, key_len, src.len, seq);
    CN_TRY(sort_fail(sst, tmp_stream_append(out, (cn_slice){header, n})));
    CN_TRY(sort_fail(sst, tmp_stream_append(out, (cn_slice){key, key_len})));
    if (src.reader == nullptr) return sort_fail(sst, tmp_stream_append(out, (cn_slice){src.mem, src.len}));
    uint8_t *chunk = sort_work_of(sst)->tail_a;
    uint32_t left = src.len;
    while (left > 0) {
        uint32_t take = left < SORT_CHUNK ? left : SORT_CHUNK;
        CN_TRY(sort_read_exact(sst, src.reader, chunk, take));
        CN_TRY(sort_fail(sst, tmp_stream_append(out, (cn_slice){chunk, take})));
        left -= take;
    }
    return CN_OK;
}

/* Emits the pending combined record, if any. */
cn_status sort_flush_pending(struct sort_state *sst, struct tmp_stream *out)
{
    if (!sst->has_pend) return CN_OK;
    sst->has_pend = false;
    const struct sort_work *work = sort_work_of(sst);
    return sort_emit(sst, out, work->pend_key, sst->pend_key_len, sst->pend_seq,
                     (struct sort_src){.mem = work->acc, .len = sst->pend_acc_len});
}

/* Ends the output stream as a run: its descriptor is the saved stream and the records it holds. */
cn_status sort_out_end(struct sort_state *sst, uint8_t *desc)
{
    struct tmp_stream *out = &sort_work_of(sst)->out_stream;
    CN_TRY(sort_flush_pending(sst, out));
    CN_TRY(sort_fail(sst, tmp_stream_seal(out)));
    tmp_stream_save(out, desc);
    memcpy(desc + TMP_SAVED_BYTES, &sst->emitted, 8);
    sst->out_open = false;
    return CN_OK;
}

/* One record from a source, in key order. unique keeps the first record of each key, combine folds the payloads of each
 * key into one record with the first seq, and a plain sorter passes every record. */
cn_status sort_push(struct sort_state *sst, struct tmp_stream *out, const uint8_t *key, uint32_t key_len, uint64_t seq,
                    struct sort_src src)
{
    struct sort_work *work = sort_work_of(sst);
    if (sst->spec.unique) {
        bool equal = false;
        if (sst->has_last) CN_TRY(sort_keys_equal(sst, work->last_key, sst->last_key_len, key, key_len, &equal));
        if (equal) return sort_drain(sst, src);
        memcpy(work->last_key, key, key_len);
        sst->last_key_len = key_len;
        sst->has_last = true;
        return sort_emit(sst, out, key, key_len, seq, src);
    }
    if (sst->spec.combine == nullptr) return sort_emit(sst, out, key, key_len, seq, src);
    bool equal = false;
    if (sst->has_pend) CN_TRY(sort_keys_equal(sst, work->pend_key, sst->pend_key_len, key, key_len, &equal));
    if (equal) {
        const uint8_t *next = work->tail_b;
        if (src.reader == nullptr) {
            next = src.mem;
        } else {
            CN_TRY(sort_payload_copy(sst, src, work->tail_b));
        }
        uint32_t acc_len = sst->pend_acc_len;
        cn_status status = sst->spec.combine(sst->spec.combine_ctx, work->acc, &acc_len, next, src.len);
        if (status != CN_OK) return sort_fail(sst, status);
        sst->pend_acc_len = acc_len;
        return CN_OK;
    }
    CN_TRY(sort_flush_pending(sst, out));
    memcpy(work->pend_key, key, key_len);
    sst->pend_key_len = key_len;
    sst->pend_seq = seq;
    CN_TRY(sort_payload_copy(sst, src, work->acc));
    sst->pend_acc_len = src.len;
    sst->has_pend = true;
    return CN_OK;
}
