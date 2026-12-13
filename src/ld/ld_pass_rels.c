/* The relationship passes. A relationship row becomes a record keyed by its source key, carrying its sequence, its target key,
 * its type and its properties. A key is the rank of its key label followed by the encodings of its key columns, so the
 * source key is merged with the node keys (KEYS), giving END1; END1 is sorted by target key and merged again, giving END2
 * keyed by (source key, type, target key, sequence). END2 sorted is the relationship order: the ids are numbered in it, and
 * it feeds KS_OUT, the reverse and type streams, and the property records.
 */
#include <stdio.h>
#include <string.h>

#include "ld_internal.h"

/* The relationship source's phases inside the pass: its first batch, its type, its properties, its rows. */
enum : uint32_t { R_BATCH = 2, R_TYPE, R_PROPS, R_ROWS };

/* Compares two keys as the sorters order them: bytes, then length. */
static int key_order(const uint8_t *a, uint32_t alen, const uint8_t *b, uint32_t blen)
{
    const uint32_t n = alen < blen ? alen : blen;
    const int c = n == 0 ? 0 : memcmp(a, b, n);
    if (c != 0)
        return c;
    return alen < blen ? -1 : alen > blen;
}

/* The current KEYS record: its key at the aux slab and its node id. */
static cn_status keys_advance(struct ld_state *st)
{
    uint8_t id[8];
    uint32_t klen = 0, plen = 0;
    const cn_status status = ld_read_var(st, 1, st->aux.ptr, &klen, id, &plen, SORT_RECORD_MAX, 8);
    if (status == CN_EOF) {
        st->have_k = false;
        return CN_OK;
    }
    CN_TRY(status);
    st->kcur_len = klen;
    st->kcur_id = get_u64le(id);
    st->have_k = true;
    return CN_OK;
}

/* Whether the node with key is in KEYS; its id in *id. Keys come in ascending order, so the merge only moves forward. */
static cn_status keys_find(struct ld_state *st, const uint8_t *key, uint32_t len, bool *found, uint64_t *id)
{
    *found = false;
    while (st->have_k && key_order(st->aux.ptr, st->kcur_len, key, len) < 0)
        CN_TRY(keys_advance(st));
    if (st->have_k && key_order(st->aux.ptr, st->kcur_len, key, len) == 0) {
        *found = true;
        *id = st->kcur_id;
    }
    return CN_OK;
}

/* Counts one more for id in the vector of counts. */
static cn_status bump(struct ld_vec *v, uint32_t count, uint64_t id)
{
    for (uint32_t i = 0; i < count; i++) {
        struct ld_count entry = {0};
        CN_TRY(ld_vec_get(v, i, &entry));
        if (entry.id == id) {
            entry.count++;
            return ld_vec_put(v, i, &entry);
        }
    }
    return CN_OK;
}

/* The index of id in the vector of counts, appended when it is not there yet. */
static cn_status find_or_add(struct ld_vec *v, uint32_t *count, uint64_t id, uint32_t *index)
{
    for (uint32_t i = 0; i < *count; i++) {
        struct ld_count entry = {0};
        CN_TRY(ld_vec_get(v, i, &entry));
        if (entry.id == id) {
            *index = i;
            return CN_OK;
        }
    }
    CN_TRY(ld_vec_put(v, *count, &(struct ld_count){.id = id}));
    *index = (*count)++;
    return CN_OK;
}

/* An end's key value cast to the type its key label's node keys have (stage 3): through its text, as a declared text
 * column reads it. A value that does not cast fails the row. The value may borrow buf, 32 bytes. */
static cn_status end_cast(struct ld_state *st, uint64_t rank, uint32_t k, uint64_t ordinal, val_ref *value, char *buf)
{
    uint64_t at = 0;
    uint8_t want = 0;
    CN_TRY(ld_key_tag_at(st, rank, k, &at));
    CN_TRY(ld_vec_get(&st->keytags, at, &want));
    const uint8_t have = value->tag == FMT_TAG_FALSE ? FMT_TAG_TRUE : value->tag;
    if (want == 0 || have == want)
        return CN_OK;
    cn_slice text = {nullptr, 0};
    int n = -1;
    switch (value->tag) {
    case FMT_TAG_STRING: text = value->u.s; break;
    case FMT_TAG_INTEGER: n = snprintf(buf, 32, "%lld", (long long)value->u.i); break;
    case FMT_TAG_FLOAT: n = snprintf(buf, 32, "%.17g", value->u.f); break;
    case FMT_TAG_TRUE: n = snprintf(buf, 32, "true"); break;
    case FMT_TAG_FALSE: n = snprintf(buf, 32, "false"); break;
    default: break;
    }
    if (n > 0)
        text = (cn_slice){(const uint8_t *)buf, (uint64_t)n};
    if (text.ptr != nullptr && io_text_cast(want, text, value) == CN_OK)
        return CN_OK;
    char message[128];
    snprintf(message, sizeof message, "relationship row %llu has an end key that does not cast to its key label's type",
             (unsigned long long)ordinal);
    return ld_fail(st, CN_ERR_CONSTRAINT, message);
}

/* One key of a relationship end into dst: the rank of its label, then the encodings of its columns in column order, read
 * from the batch row. second reads the target's cells. Returns its length. With missing 'create' the end also goes to
 * ENDS with its columns' values, which a created node stores; pay is free until the row's payload is made. */
static cn_status end_key(struct ld_state *st, const struct exec_batch *batch, uint32_t row, uint64_t ordinal,
                         struct ld_vec *columns, uint32_t count, bool second, uint64_t rank, uint8_t *dst, uint32_t *len)
{
    uint8_t *vals = st->pay.ptr;
    uint32_t at = 4;
    put_u32le(vals, count);
    put_u64be(dst, rank);
    uint32_t n = 8;
    for (uint32_t k = 0; k < count; k++) {
        uint32_t column = 0;
        CN_TRY(ld_vec_get(columns, k, &column));
        val_ref value = {0};
        CN_TRY(second ? ld_cell2(st, batch, column + 1, row, &value) : ld_cell(st, batch, column + 1, row, &value));
        if (value.tag == FMT_TAG_NULL) {
            char message[96];
            snprintf(message, sizeof message, "relationship row %llu has no key at an end", (unsigned long long)ordinal);
            return ld_fail(st, CN_ERR_CONSTRAINT, message);
        }
        char buf[32];
        CN_TRY(end_cast(st, rank, k, ordinal, &value, buf));
        uint32_t part = 0;
        CN_TRY(ld_encode_key(st, &value, dst + n, SORT_RECORD_MAX - n, &part));
        n += part;
        if (st->rels_early) {
            if (at + 4 > LD_PAYLOAD_MAX)
                return ld_fail(st, CN_ERR_UNSUPPORTED, "a relationship end above the loader's record limit");
            CN_TRY(ld_encode_value(st, &value, vals + at + 4, LD_PAYLOAD_MAX - at - 4, &part));
            put_u32le(vals + at, part);
            at += 4 + part;
        }
    }
    *len = n;
    return st->rels_early ? ld_put_var(st, LD_S_ENDS, dst, n, vals, at) : CN_OK;
}

/* One relationship row into the source sorter. Payload: the sequence, the target key's length and key, the type's id,
 * then each property as (property, length, encoding). */
static cn_status parse_rel_row(struct ld_state *st, const struct exec_batch *batch, uint32_t row)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    uint8_t *aux = st->aux.ptr;
    val_ref ordinal = {0};
    CN_TRY(ld_cell(st, batch, 0, row, &ordinal));
    if (ordinal.tag != FMT_TAG_INTEGER || (uint64_t)ordinal.u.i >= LD_ROWS_PER_SOURCE_MAX)
        return ld_fail(st, CN_ERR_UNSUPPORTED, "a relationship source has more rows than the loader numbers");
    const uint64_t seq = ld_seq(st->src_index, (uint64_t)ordinal.u.i);
    uint32_t src_len = 0, dst_len = 0;
    CN_TRY(end_key(st, batch, row, (uint64_t)ordinal.u.i, &st->keycols, st->n_keycols, false, st->src_rank, work + WORK_KEY_AT,
                   &src_len));
    CN_TRY(end_key(st, batch, row, (uint64_t)ordinal.u.i, &st->keycols2, st->n_keycols2, true, st->dst_rank, aux, &dst_len));
    uint8_t *payload = pay;
    put_u64le(payload, seq);
    put_u32le(payload + 8, dst_len);
    memcpy(payload + 12, aux, dst_len);
    uint64_t type_id = 0;
    if (st->type_col == UINT32_MAX) {
        struct ld_count type = {0};
        CN_TRY(ld_vec_get(&st->rtypes, st->rel_type_index, &type));
        type_id = type.id;
    } else {
        // The type is the cell's name, joined with its id after the names pass; the placeholder is 0 until then.
        val_ref name = {0};
        CN_TRY(ld_cell(st, batch, st->type_col + 1, row, &name));
        if (name.tag == FMT_TAG_NULL || (name.tag == FMT_TAG_STRING && name.u.s.len == 0)) {
            char message[96];
            snprintf(message, sizeof message, "row %llu of source %llu has no type", (unsigned long long)ordinal.u.i,
                     (unsigned long long)st->src_index);
            return ld_fail(st, CN_ERR_CONSTRAINT, message);
        }
        if (name.tag != FMT_TAG_STRING)
            return ld_fail(st, CN_ERR_TYPE, "a type column holds strings");
        uint8_t place[12];
        put_u64le(place, seq);
        put_u32le(place + 8, 0);
        CN_TRY(ld_sort_add(st, name.u.s.ptr, (uint32_t)name.u.s.len, seq, place, sizeof place));
    }
    put_u64le(payload + 12 + dst_len, type_id);
    uint32_t pos = 20 + dst_len;
    for (uint32_t k = 0; k < st->rel_cols; k++) {
        struct ld_rcol col = {0};
        CN_TRY(ld_vec_get(&st->rcols, k, &col));
        val_ref value = {0};
        CN_TRY(ld_cell(st, batch, col.column + 1, row, &value));
        if (value.tag == FMT_TAG_NULL)
            continue;
        if (pos + 12 > LD_PAYLOAD_MAX)
            return ld_fail(st, CN_ERR_UNSUPPORTED, "a relationship row above the loader's record limit is not available yet");
        // The property's index in rprops: the id is looked up once, where the record is written.
        put_u64le(payload + pos, col.prop);
        uint32_t enc_len = 0;
        CN_TRY(ld_encode_value(st, &value, payload + pos + 12, LD_PAYLOAD_MAX - pos - 12, &enc_len));
        put_u32le(payload + pos + 8, enc_len);
        pos += 12 + enc_len;
    }
    return ld_put_var(st, LD_S_RROWS, work + WORK_KEY_AT, src_len, payload, pos);
}

cn_status ld_pass_rel_parse(struct ld_state *st)
{
    struct exec_batch *batch = (struct exec_batch *)st->batch.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_sort_open(st, SORT_RECORD_MAX));
        CN_TRY(ld_stream_open(st, LD_S_RROWS));
        if (st->rels_early)
            CN_TRY(ld_stream_open(st, LD_S_ENDS));
        if (st->resume != LD_RELS)
            st->cur_source = 0;
        st->sub = 1;
    }
    for (;;) {
        if (st->resume == LD_RELS) {
            CN_TRY(ld_batch_resume(st, LD_RELS));
            batch = (struct exec_batch *)st->batch.ptr;
            st->sub = R_TYPE;
        } else if (!st->source_open) {
            uint32_t index = 0;
            CN_TRY(ld_next_source(st, LD_RELS, &index));
            if (index == st->spec.n_sources) {
                CN_TRY(ld_stream_seal(st, LD_S_RROWS));
                if (st->rels_early)
                    CN_TRY(ld_stream_seal(st, LD_S_ENDS));
                return CN_OK;
            }
            st->src_index = index;
            st->cur_source = index + 1;
            CN_TRY(ld_rel_source_begin(st, index));
            st->sub = R_BATCH;
        }
        if (st->sub == R_BATCH) {
            // The first batch: a CSV header is known after it.
            st->exec->wait = &st->wait;
            const cn_status status = io_reader_next(&st->reader, batch);
            if (status == CN_WAIT)
                return CN_WAIT;
            if (status != CN_EOF)
                CN_TRY(status);
            st->batch_rows = status == CN_EOF ? 0 : batch->rows;
            st->batch_row = 0;
            struct io_schema schema = {0};
            CN_TRY(io_reader_schema(&st->reader, &schema));
            if (schema.n_columns != st->src.n_columns)
                return ld_fail(st, CN_ERR_ARGUMENT, "a relationship source's declared columns differ from its header");
            st->sub = R_TYPE;
        }
        if (st->sub == R_TYPE) {
            // The constant type: found in the list of types, or added to it. A source with a type column has none.
            if (st->type_col == UINT32_MAX) {
                uint64_t id = 0;
                CN_TRY(ld_intern_name(st, FMT_NAME_RTYPE, st->src.type, &id));
                uint32_t t = 0;
                CN_TRY(find_or_add(&st->rtypes, &st->rel_types, id, &t));
                st->rel_type_index = t;
            }
            st->at = 0;
            st->sub = R_PROPS;
        }
        if (st->sub == R_PROPS) {
            for (; st->at < st->rel_cols; st->at++) {
                struct ld_rcol col = {0};
                CN_TRY(ld_vec_get(&st->rcols, st->at, &col));
                struct ld_column lc = {0};
                CN_TRY(st->src.column(st->src.column_ctx, col.column, &lc));
                cn_slice name = lc.property;
                if (name.len == 0) {
                    struct io_schema schema = {0};
                    CN_TRY(io_reader_schema(&st->reader, &schema));
                    struct io_column header = {0};
                    CN_TRY(schema.column(schema.ctx, col.column, &header));
                    name = header.name;
                }
                uint64_t id = 0;
                CN_TRY(ld_intern_name(st, FMT_NAME_PROPERTY, name, &id));
                uint32_t p = 0;
                CN_TRY(find_or_add(&st->rprops, &st->rel_props, id, &p));
                col.prop = p;
                CN_TRY(ld_vec_put(&st->rcols, st->at, &col));
            }
            st->sub = R_ROWS;
        }
        if (st->sub == R_ROWS) {
            for (;;) {
                if (st->spec.batch_rows != 0 && st->rows_read == st->spec.batch_rows) {
                    if (st->rels_early)
                        CN_TRY(ld_stream_seal(st, LD_S_ENDS));
                    return ld_batch_cut(st, LD_S_RROWS);
                }
                if (st->batch_row >= st->batch_rows) {
                    st->exec->wait = &st->wait;
                    const cn_status status = io_reader_next(&st->reader, batch);
                    if (status == CN_WAIT)
                        return CN_WAIT;
                    if (status == CN_EOF)
                        break;
                    CN_TRY(status);
                    st->batch_rows = batch->rows;
                    st->batch_row = 0;
                    continue;
                }
                CN_TRY(parse_rel_row(st, batch, st->batch_row));
                st->batch_row++;
                st->rows_read++;
            }
            ld_source_close(st);
        }
    }
}

/* A missing end: under LD_MISSING_REJECT the row is rejected here; otherwise the merges report it, so it is not resolved. */
static cn_status km_miss(struct ld_state *st, uint64_t seq, uint8_t end, bool *resolved)
{
    *resolved = st->spec.missing == LD_MISSING_REJECT;
    return *resolved ? ld_miss(st, seq, end) : CN_OK;
}

static cn_status km_row(struct ld_state *st, const uint8_t *src, uint32_t src_len, const uint8_t *pay, uint32_t plen,
                        uint64_t seq, bool *resolved)
{
    const uint32_t dst_len = get_u32le(pay + 8);
    const uint32_t props_at = 20 + dst_len;
    bool found = false;
    uint64_t src_id = 0, dst_id = 0;
    CN_TRY(ld_keymap_find(st, src, src_len, &found, &src_id));
    if (!found)
        return km_miss(st, seq, LD_END_SOURCE, resolved);
    CN_TRY(ld_keymap_find(st, pay + 12, dst_len, &found, &dst_id));
    if (!found)
        return km_miss(st, seq, LD_END_TARGET, resolved);
    *resolved = true;
    uint8_t key[32];
    put_u64be(key, src_id);
    put_u64be(key + 8, get_u64le(pay + 12 + dst_len));
    put_u64be(key + 16, dst_id);
    put_u64be(key + 24, seq);
    CN_TRY(ld_put_var(st, LD_S_END2, key, sizeof key, pay + props_at, plen - props_at));
    st->n_rels++;
    return CN_OK;
}

/* A missing end is named by the merges, so the rows are joined again into the sorter. */
static cn_status km_back(struct ld_state *st)
{
    ld_reader_close(st, 0);
    ld_reader_close(st, 1);
    ld_stream_drop(st, LD_S_END2);
    ld_keymap_release(st);
    st->sub = 0;
    return ld_pass_rel_join(st);
}

/* With the key map on, each row's END2 record is written here, from the map; otherwise it goes to the source sorter. */
cn_status ld_pass_rel_join(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_RROWS));
        CN_TRY(ld_reader_open(st, 1, LD_S_TIDS_SORTED));
        if (st->keymap_on) {
            CN_TRY(ld_stream_open(st, LD_S_END2));
            st->n_rels = 0;
        } else {
            CN_TRY(ld_sort_open(st, SORT_RECORD_MAX));
        }
        CN_TRY(ld_ids_advance(st));
        st->sub = 1;
    }
    for (;;) {
        uint32_t klen = 0, plen = 0;
        const cn_status status = ld_read_var(st, 0, work, &klen, pay, &plen, SORT_RECORD_MAX, LD_PAYLOAD_MAX);
        if (status == CN_EOF)
            break;
        CN_TRY(status);
        const uint64_t seq = get_u64le(pay);
        if (st->have_ids && st->ids_seq < seq)
            return CN_ERR_CORRUPT_TEMP;
        if (st->have_ids && st->ids_seq == seq) {
            uint32_t t = 0;
            CN_TRY(find_or_add(&st->rtypes, &st->rel_types, st->ids_id, &t));
            // The type follows the target key: the sequence (8), the key's length (4) and the key.
            put_u64le(pay + 12 + get_u32le(pay + 8), st->ids_id);
            CN_TRY(ld_ids_advance(st));
        }
        if (!st->keymap_on) {
            CN_TRY(ld_sort_add(st, work, klen, seq, pay, plen));
            continue;
        }
        bool resolved = false;
        CN_TRY(km_row(st, work, klen, pay, plen, seq, &resolved));
        if (!resolved)
            return km_back(st);
    }
    const bool via_map = st->keymap_on;
    ld_reader_close(st, 0);
    ld_reader_close(st, 1);
    ld_stream_drop(st, LD_S_RROWS);
    ld_stream_drop(st, LD_S_TIDS_SORTED);
    if (!via_map)
        return CN_OK;
    ld_keymap_release(st);
    st->keymap_used = true;
    return ld_stream_seal(st, LD_S_END2);
}

/* The sorted relationship rows back out as RS: source key, then the payload. */
cn_status ld_pass_rel_sort_src(struct ld_state *st)
{
    CN_TRY(ld_sort_finish(st));
    CN_TRY(ld_stream_open(st, LD_S_RS));
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        bool eof = false;
        CN_TRY(ld_sort_next(st, &key, &payload, &eof));
        if (eof)
            break;
        CN_TRY(ld_put_var(st, LD_S_RS, key.ptr, (uint32_t)key.len, payload.ptr, (uint32_t)payload.len));
    }
    ld_sort_close(st);
    return ld_stream_seal(st, LD_S_RS);
}

/* RS merged with KEYS: END1 is (target key; sequence, source id, type, properties). */
cn_status ld_pass_rel_merge_src(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_RS));
        CN_TRY(ld_reader_open(st, 1, LD_S_KEYS));
        CN_TRY(ld_stream_open(st, LD_S_END1));
        CN_TRY(keys_advance(st));
        st->sub = 1;
    }
    for (;;) {
        uint32_t klen = 0, plen = 0;
        const cn_status status = ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &plen,
                                             SORT_RECORD_MAX, LD_PAYLOAD_MAX);
        if (status == CN_EOF)
            break;
        CN_TRY(status);
        bool found = false;
        uint64_t src_id = 0;
        CN_TRY(keys_find(st, work + WORK_KEY_AT, klen, &found, &src_id));
        const uint8_t *payload = pay;
        const uint64_t seq = get_u64le(payload);
        const uint32_t dst_len = get_u32le(payload + 8);
        if (!found) {
            if (st->spec.missing != LD_MISSING_REJECT)
                return ld_end_missing(st, get_u64be(work + WORK_KEY_AT), seq, "source");
            CN_TRY(ld_miss(st, seq, LD_END_SOURCE));
            continue;
        }
        // The record: the target key, then its payload (the sequence, the source id, the type, the properties).
        const uint32_t props_len = plen - (20 + dst_len);
        uint8_t head[24], len4[4];
        put_u64le(head, seq);
        put_u64le(head + 8, src_id);
        memcpy(head + 16, payload + 12 + dst_len, 8);
        put_u32le(len4, dst_len);
        CN_TRY(ld_stream_put(st, LD_S_END1, len4, 4));
        CN_TRY(ld_stream_put(st, LD_S_END1, payload + 12, dst_len));
        put_u32le(len4, 24 + props_len);
        CN_TRY(ld_stream_put(st, LD_S_END1, len4, 4));
        CN_TRY(ld_stream_put(st, LD_S_END1, head, 24));
        CN_TRY(ld_stream_put(st, LD_S_END1, payload + 20 + dst_len, props_len));
    }
    ld_reader_close(st, 0);
    ld_reader_close(st, 1);
    ld_stream_drop(st, LD_S_RS);
    return ld_stream_seal(st, LD_S_END1);
}

cn_status ld_pass_rel_sort_dst(struct ld_state *st)
{
    return ld_sort_stream(st, LD_S_END1, LD_S_END1_SORTED, 0, true);
}

/* END1 sorted by target key merged with KEYS: END2 is keyed by (source key, type, target id, sequence), with the properties. */
cn_status ld_pass_rel_merge_dst(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_END1_SORTED));
        CN_TRY(ld_reader_open(st, 1, LD_S_KEYS));
        CN_TRY(ld_stream_open(st, LD_S_END2));
        CN_TRY(keys_advance(st));
        st->n_rels = 0;
        st->sub = 1;
    }
    for (;;) {
        uint32_t klen = 0, plen = 0;
        const cn_status status = ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &plen,
                                             SORT_RECORD_MAX, LD_PAYLOAD_MAX);
        if (status == CN_EOF)
            break;
        CN_TRY(status);
        bool found = false;
        uint64_t dst_id = 0;
        CN_TRY(keys_find(st, work + WORK_KEY_AT, klen, &found, &dst_id));
        const uint8_t *payload = pay;
        const uint64_t seq = get_u64le(payload), src_id = get_u64le(payload + 8), type = get_u64le(payload + 16);
        if (!found) {
            if (st->spec.missing != LD_MISSING_REJECT)
                return ld_end_missing(st, get_u64be(work + WORK_KEY_AT), seq, "target");
            CN_TRY(ld_miss(st, seq, LD_END_TARGET));
            continue;
        }
        uint8_t key[32];
        put_u64be(key, src_id);
        put_u64be(key + 8, type);
        put_u64be(key + 16, dst_id);
        put_u64be(key + 24, seq);
        CN_TRY(ld_put_var(st, LD_S_END2, key, sizeof key, payload + 24, plen - 24));
        st->n_rels++;
    }
    ld_reader_close(st, 0);
    ld_reader_close(st, 1);
    ld_stream_drop(st, LD_S_END1_SORTED);
    return ld_stream_seal(st, LD_S_END2);
}

cn_status ld_pass_rel_sort_order(struct ld_state *st)
{
    return ld_sort_stream(st, LD_S_END2, LD_S_END2_SORTED, 32, false);
}

/* A relationship with a missing end, rejected: its record goes to the reject stream now, as the reader writes a rejected row
 * (ld_reject_text): source ordinal, row, offset (empty: the batch holds no offset per row), reason, raw bytes (empty: the
 * row's text is not kept). */
cn_status ld_miss(struct ld_state *st, uint64_t seq, uint8_t end)
{
    char line[128];
    const int n = snprintf(line, sizeof line, "%u,%llu,,\"%s\",\"\"\n", (unsigned)(seq >> 48),
                           (unsigned long long)(seq & (LD_ROWS_PER_SOURCE_MAX - 1)),
                           end == LD_END_TARGET ? "no target node" : "no source node");
    st->missed++;
    return ld_reject_text(st, (const uint8_t *)line, (uint32_t)n);
}

/* KS_OUT from the relationship order: each relationship's id counts up from 0, its property set, and the property records. */
cn_status ld_pass_rel_build_out(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        // A new instance's ids are its sequence's first value plus the order's rank.
        CN_TRY(txn_seq_take(st->exec->txn, FMT_SEQ_REL_ID, st->instance, st->n_rels, &st->wait, &st->rel_base));
        st->rel_next = st->rel_base;
        CN_TRY(ld_reader_open(st, 0, LD_S_END2_SORTED));
        CN_TRY(ld_stream_open(st, LD_S_EPROPS));
        CN_TRY(store_tree_build_open(st->exec->txn, FMT_KS_OUT, st->instance, 0, &st->build));
        st->build_open = true;
        st->rec_loaded = false;
        st->sub = 1;
    }
    for (;;) {
        if (!st->rec_loaded) {
            uint32_t klen = 0;
            const cn_status status = ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &st->rec_len,
                                                 SORT_RECORD_MAX, LD_PAYLOAD_MAX);
            if (status == CN_EOF)
                break;
            CN_TRY(status);
            st->cur_id = st->rel_next++;
            st->rec_loaded = true;
            st->sub = 2;
        }
        const uint8_t *payload = pay;
        if (st->sub == 2) {
            // The property ids in ascending order; no properties is the set 0.
            uint32_t n = 0, pos = 0;
            while (pos < st->rec_len) {
                struct ld_count prop = {0};
                CN_TRY(ld_vec_get(&st->rprops, get_u64le(payload + pos), &prop));
                CN_TRY(ld_vec_put(&st->set_ids, n++, &prop.id));
                pos += 12 + get_u32le(payload + pos + 8);
            }
            CN_TRY(ld_set_read(st, n));
            uint64_t *ids = ld_ids(st);
            ld_ids_sort(ids, n);
            st->rel_set_len = n;
            if (n == 0) {
                st->rel_set_id = 0;
            } else {
                bool same = st->rel_cached && st->rel_set_len == st->rel_cache_len;
                for (uint32_t i = 0; same && i < n; i++)
                    same = ids[i] == st->rel_set_cache[i];
                if (!same) {
                    const bool cacheable = n <= LD_SET_CACHE_MAX;
                    if (cacheable) {
                        memcpy(st->rel_set_cache, ids, (uint64_t)n * sizeof(uint64_t));
                        st->rel_cache_len = n;
                    }
                    st->rel_cached = false;
                    CN_TRY(ld_intern_set(st, FMT_NAME_PROP_SET, cacheable ? st->rel_set_cache : ids, n, &st->rel_set_id));
                    st->rel_cached = cacheable;
                }
            }
            st->sub = 3;
        }
        if (st->sub == 3) {
            // KS_OUT: (source, type, target, id) with the property set as its one column.
            uint8_t key[2 + 8 + 32];
            key[0] = (uint8_t)(FMT_KS_OUT >> 8);
            key[1] = (uint8_t)FMT_KS_OUT;
            put_u64be(key + 2, st->instance);
            memcpy(key + 10, work + WORK_KEY_AT, 24);
            put_u64be(key + 34, st->cur_id);
            uint8_t value[8];
            put_u64le(value, st->rel_set_id);
            CN_TRY(store_tree_build_add(&st->build, &st->wait, (cn_slice){key, sizeof key}, (cn_slice){value, 8}, false));
            st->sub = 4;
        }
        if (st->sub == 4) {
            // The property records and the counts.
            const uint8_t *type_at = work + WORK_KEY_AT + 8;
            const uint64_t type = get_u64be(type_at);
            CN_TRY(bump(&st->rtypes, st->rel_types, type));
            uint32_t pos = 0;
            while (pos < st->rec_len) {
                struct ld_count prop = {0};
                CN_TRY(ld_vec_get(&st->rprops, get_u64le(payload + pos), &prop));
                CN_TRY(ld_count_at(&st->rprops, get_u64le(payload + pos)));
                const uint32_t enc_len = get_u32le(payload + pos + 8);
                uint8_t key[16];
                put_u64be(key, prop.id);
                put_u64be(key + 8, st->cur_id);
                CN_TRY(ld_put_var(st, LD_S_EPROPS, key, sizeof key, payload + pos + 12, enc_len));
                pos += 12 + enc_len;
            }
            st->rec_loaded = false;
            st->sub = 2;
        }
    }
    CN_TRY(store_tree_build_end(&st->build, &st->wait, &st->refs[4]));
    st->build_open = false;
    ld_reader_close(st, 0);
    return ld_stream_seal(st, LD_S_EPROPS);
}

cn_status ld_pass_rel_sort_eprops(struct ld_state *st)
{
    return ld_sort_stream(st, LD_S_EPROPS, LD_S_EPROPS_SORTED, LD_KEY_BYTES, false);
}

cn_status ld_pass_rel_build_eprops(struct ld_state *st)
{
    return ld_build_tree(st, LD_S_EPROPS_SORTED, FMT_KS_EPROP, LD_KEY_BYTES, true, 7);
}

/* The reverse and type streams from the relationship order, each row keyed by its relationship id. */
cn_status ld_pass_rel_streams(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_END2_SORTED));
        CN_TRY(ld_stream_open(st, LD_S_IN));
        CN_TRY(ld_stream_open(st, LD_S_RTYPE));
        st->rel_next = st->rel_base;
        st->sub = 1;
    }
    for (;;) {
        uint32_t klen = 0, plen = 0;
        const cn_status status = ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &plen,
                                             SORT_RECORD_MAX, LD_PAYLOAD_MAX);
        if (status == CN_EOF)
            break;
        CN_TRY(status);
        const uint8_t *key = work + WORK_KEY_AT;
        const uint64_t rel_id = st->rel_next++;
        // (target, type, source, id) for KS_IN, from the key's (source, type, target).
        uint8_t in_key[32];
        memcpy(in_key, key + 16, 8);
        memcpy(in_key + 8, key + 8, 8);
        memcpy(in_key + 16, key, 8);
        put_u64be(in_key + 24, rel_id);
        CN_TRY(ld_put_var(st, LD_S_IN, in_key, sizeof in_key, nullptr, 0));
        uint8_t type_key[24];
        memcpy(type_key, key + 8, 8);
        memcpy(type_key + 8, key, 8);
        put_u64be(type_key + 16, rel_id);
        CN_TRY(ld_put_var(st, LD_S_RTYPE, type_key, sizeof type_key, nullptr, 0));
    }
    ld_reader_close(st, 0);
    ld_stream_drop(st, LD_S_END2_SORTED);
    CN_TRY(ld_stream_seal(st, LD_S_IN));
    return ld_stream_seal(st, LD_S_RTYPE);
}

cn_status ld_pass_rel_sort_in(struct ld_state *st)
{
    return ld_sort_stream(st, LD_S_IN, LD_S_IN_SORTED, 32, false);
}

cn_status ld_pass_rel_build_in(struct ld_state *st)
{
    return ld_build_tree(st, LD_S_IN_SORTED, FMT_KS_IN, 32, false, 5);
}

cn_status ld_pass_rel_sort_rtype(struct ld_state *st)
{
    return ld_sort_stream(st, LD_S_RTYPE, LD_S_RTYPE_SORTED, 24, false);
}

cn_status ld_pass_rel_build_rtype(struct ld_state *st)
{
    return ld_build_tree(st, LD_S_RTYPE_SORTED, FMT_KS_RTYPE, 24, false, 6);
}

struct ld_synthetic ld_test_synthetic;

cn_status ld_synthetic_begin(struct ld_state *st)
{
    const uint64_t nodes = st->result.nodes_loaded + st->result.nodes_created;
    if (st->append || ld_test_synthetic.src >= nodes || ld_test_synthetic.dst >= nodes)
        return CN_ERR_ARGUMENT;
    CN_TRY(ld_intern_name(st, FMT_NAME_RTYPE, ld_test_synthetic.type, &st->synth_type));
    uint32_t t = 0;
    CN_TRY(find_or_add(&st->rtypes, &st->rel_types, st->synth_type, &t));
    st->n_rels = ld_test_synthetic.n;
    st->rows_read += ld_test_synthetic.n;
    return CN_OK;
}

bool ld_synthetic_stream(const struct ld_state *st, uint32_t which)
{
    return st->synthetic && (which == LD_S_END2_SORTED || which == LD_S_IN || which == LD_S_IN_SORTED ||
                             which == LD_S_RTYPE || which == LD_S_RTYPE_SORTED);
}

/* Between one pair, the relationship order (source, type, target, sequence) is also the reverse order and the type order
 * once numbered, so each run is the same rows: record i is relationship rel_base + i. */
uint32_t ld_synthetic_record(const struct ld_state *st, uint32_t which, uint64_t i, uint8_t *key)
{
    const uint64_t src = st->base_id + ld_test_synthetic.src, dst = st->base_id + ld_test_synthetic.dst;
    if (which == LD_S_END2_SORTED) {
        put_u64be(key, src);
        put_u64be(key + 8, st->synth_type);
        put_u64be(key + 16, dst);
        put_u64be(key + 24, i);
        return 32;
    }
    if (which == LD_S_IN || which == LD_S_IN_SORTED) {
        put_u64be(key, dst);
        put_u64be(key + 8, st->synth_type);
        put_u64be(key + 16, src);
        put_u64be(key + 24, st->rel_base + i);
        return 32;
    }
    put_u64be(key, st->synth_type);
    put_u64be(key + 8, src);
    put_u64be(key + 16, st->rel_base + i);
    return 24;
}
