/* The parse pass: each row of each node source, into NROWS in input order, keyed by the rank of its key label and the
 * encodings of its key columns in column order (empty for an unkeyed row). Side ranges point to the labels and stored properties. The names of the label
 * columns go to the names sorter with the row's place. */
#include <stdio.h>
#include <string.h>

#include "ld_internal.h"
#include "val.h"

/* The phases of one node source inside the pass: its first batch, its labels, its columns, its label set, its rows. */
enum : uint32_t { P_BATCH = 2, P_LABELS, P_COLS, P_LABEL_SET, P_ROWS };

/* A value encoding into a fixed buffer, for val_encode. */
struct encode_sink {
    struct val_sink sink;
    uint8_t *ptr;
    uint32_t len, cap;
    bool full;
};

static cn_status encode_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct encode_sink *out = (struct encode_sink *)(void *)sink;
    // Past the buffer only the length counts, to tell a large value from a record that is full.
    if (out->full || n > out->cap - out->len)
        out->full = true;
    else
        memcpy(out->ptr + out->len, bytes, n);
    out->len = n > UINT32_MAX - out->len ? UINT32_MAX : out->len + n;
    return CN_OK;
}

/* A value of any type above FMT_INLINE_VALUE_MAX encoded bytes: its content goes into a temp large value of the
 * loader's own, and the encoding is the large-value tag and the value's lob locator. The record carries the reference;
 * the tree build copies the content into the database and releases the temp value. */
static cn_status encode_lob(struct ld_state *st, const val_ref *value, uint8_t *dst, uint32_t cap, uint32_t *len)
{
    if (cap < 1 + sizeof(lob_loc))
        return CN_ERR_INTERNAL;
    lob_loc loc;
    if (value->tag == FMT_TAG_LOB_REF) {
        CN_TRY(ld_lob_copy(st, value, &loc));
    } else {
        const bool text = value->tag == FMT_TAG_STRING || value->tag == FMT_TAG_BYTES || value->tag == FMT_TAG_IRI;
        struct val_builder builder;
        cn_status status = text ? val_builder_init(&builder, &st->exec->run, value->tag)
                                : val_builder_init_encoded(&builder, &st->exec->run, value->tag);
        if (status == CN_OK)
            status = val_builder_append(&builder, value->u.s);
        val_ref out = {0};
        if (status == CN_OK)
            status = val_builder_finish(&builder, &out);
        val_builder_close(&builder);
        CN_TRY(status);
        if (out.tag != FMT_TAG_LOB_REF)
            return CN_ERR_INTERNAL;
        memcpy(&loc, out.u.raw, sizeof loc);
    }
    dst[0] = FMT_TAG_LOB_REF;
    memcpy(dst + 1, &loc, sizeof loc);
    *len = 1 + sizeof(lob_loc);
    return CN_OK;
}

/* One value's encoding at dst, cap bytes at most. A value whose encoding would pass FMT_INLINE_VALUE_MAX goes to a temp
 * large value (encode_lob). */
cn_status ld_encode_value(struct ld_state *st, const val_ref *value, uint8_t *dst, uint32_t cap, uint32_t *len)
{
    if (value->tag == FMT_TAG_LOB_REF)
        return encode_lob(st, value, dst, cap, len);
    struct encode_sink sink = {{encode_write}, dst, 0, cap, false};
    cn_status status = val_encode(value, &sink.sink);
    // The bytes fit in a batch cell, but their tag and length can push the encoding over the inline limit.
    if (status == CN_ERR_UNSUPPORTED)
        return encode_lob(st, value, dst, cap, len);
    CN_TRY(status);
    CN_ASSERT(!sink.full);
    *len = sink.len;
    return CN_OK;
}

cn_status ld_append_bytes(struct ld_state *st, const void *bytes, uint32_t n)
{
    CN_TRY(pc_array_write_run(&st->side.arr, st->side_len, n, bytes));
    st->side_len += n;
    return CN_OK;
}

static cn_status encode_field(struct ld_state *st, uint64_t index, const val_ref *value, uint8_t *buf, uint32_t *used)
{
    uint32_t len;
    // Created endpoints need a full index because the property id is patched later.
    bool small = !st->rels_early && index < 63;
    uint32_t header = small ? 2 : 12;
    CN_TRY(ld_encode_value(st, value, buf + header, FMT_INLINE_VALUE_MAX, &len));
    if (small) {
        static_assert(FMT_INLINE_VALUE_MAX < 1024);
        buf[0] = (uint8_t)((index << 2) | (len >> 8));
        buf[1] = (uint8_t)len;
    } else if (st->rels_early) {
        put_u64le(buf, index);
        put_u32le(buf + 8, len);
    } else {
        put_u32le(buf, (len << 8) | 255);
        put_u64le(buf + 4, index);
    }
    *used += header + len;
    return CN_OK;
}

cn_status ld_stage_field(struct ld_state *st, uint64_t index, const val_ref *value)
{
    uint8_t buf[12 + FMT_INLINE_VALUE_MAX];
    uint32_t used = 0;
    CN_TRY(encode_field(st, index, value, buf, &used));
    return ld_append_bytes(st, buf, used);
}

cn_status ld_next_field(struct ld_state *st, uint64_t *at, uint64_t end, struct ld_field *field)
{
    uint8_t head[12];
    if (*at > end || end - *at < 2) return CN_ERR_CORRUPT_TEMP;
    CN_TRY(ld_vec_read(&st->side, *at, 2, head));
    if (st->rels_early || head[0] == 255) {
        if (end - *at < sizeof head) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(ld_vec_read(&st->side, *at + 2, 10, head + 2));
        *at += sizeof head;
        field->index = get_u64le(head + (st->rels_early ? 0 : 4));
        field->len = st->rels_early ? get_u32le(head + 8) : get_u32le(head) >> 8;
    } else {
        field->index = head[0] >> 2;
        field->len = ((uint32_t)(head[0] & 3) << 8) | head[1];
        *at += 2;
    }
    if (!field->len || field->len > sizeof field->bytes || field->len > end - *at) return CN_ERR_CORRUPT_TEMP;
    CN_TRY(ld_vec_read(&st->side, *at, field->len, field->bytes));
    *at += field->len;
    return CN_OK;
}

struct key_sink {
    struct val_sink sink;
    struct ld_state *st;
    uint8_t *dst;
    uint32_t len;
};

static cn_status key_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct key_sink *out = (struct key_sink *)(void *)sink;
    if (out->len < LD_KEY_PREFIX) {
        uint32_t take = LD_KEY_PREFIX - out->len;
        if (take > n) take = n;
        memcpy(out->dst + out->len, bytes, take);
        out->len += take;
        n -= take;
        bytes += take;
    }
    if (!n) return CN_OK;
    struct pc_array *tails = &out->st->tails.arr;
    uint64_t start = pc_array_size(tails);
    if (out->len == LD_KEY_PREFIX) put_u64le(out->dst + LD_KEY_PREFIX, start);
    CN_TRY(pc_array_write_run(tails, start, n, bytes));
    put_u64le(out->dst + LD_KEY_PREFIX + 8, start + n);
    out->len = SORT_PREFIX_MAX;
    return CN_OK;
}

cn_status ld_encode_key(struct ld_state *st, const val_ref *value, uint8_t *dst, uint32_t *len)
{
    struct key_sink sink = {{key_write}, st, dst, *len};
    CN_TRY(val_key(value, VAL_CMP_CYPHER, st->exec->run.pool, &sink.sink));
    *len = sink.len;
    return CN_OK;
}

/* The current node source's columns: its stored ones (properties, and key columns, which are stored under their names),
 * and its key columns in column order. */
static cn_status node_columns(struct ld_state *st)
{
    st->n_cols = 0;
    st->n_keycols = 0;
    st->n_dcols = 0;
    for (uint32_t i = 0; i < st->src.n_columns; i++) {
        struct ld_column lc = {0};
        CN_TRY(st->src.column(st->src.column_ctx, i, &lc));
        switch (lc.role) {
        case LD_COL_SKIP: break;
        case LD_COL_PROPERTY:
        case LD_COL_KEY:
            CN_TRY(ld_vec_put(&st->cols, st->n_cols++, &(struct ld_col){.column = i, .role = lc.role}));
            if (lc.role == LD_COL_KEY)
                CN_TRY(ld_vec_put(&st->keycols, st->n_keycols++, &i));
            break;
        case LD_COL_KEY_ONLY: CN_TRY(ld_vec_put(&st->keycols, st->n_keycols++, &i)); break;
        case LD_COL_LABEL: CN_TRY(ld_vec_put(&st->labcols, st->n_dcols++, &i)); break;
        default: return ld_fail(st, CN_ERR_ARGUMENT, "a node source column is a key, a property or a label column");
        }
    }
    return CN_OK;
}

/* One node row. */
static cn_status parse_row(struct ld_state *st, const struct exec_batch *batch, uint32_t row)
{
    val_ref ordinal = {0};
    CN_TRY(ld_cell(st, batch, 0, row, &ordinal));
    if (ordinal.tag != FMT_TAG_INTEGER)
        return ld_fail(st, CN_ERR_INTERNAL, "the reader gave a row without its ordinal");
    uint64_t seq = 0;
    CN_TRY(ld_seq(st, (uint64_t)ordinal.u.i, &seq));
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    uint32_t key_len = 0;
    if (st->n_keycols != 0) {
        put_u64be(work, st->key_rank);
        key_len = 8;
        for (uint32_t k = 0; k < st->n_keycols; k++) {
            uint32_t column = 0;
            CN_TRY(ld_vec_get(&st->keycols, k, &column));
            val_ref key = {0};
            CN_TRY(ld_cell(st, batch, column + 1, row, &key));
            if (key.tag == FMT_TAG_NULL) {
                char message[96];
                snprintf(message, sizeof message, "row %llu of the node source has no key", (unsigned long long)ordinal.u.i);
                return ld_fail(st, CN_ERR_CONSTRAINT, message);
            }
            // The first node key of each column gives the type relationship ends are cast to.
            uint64_t at = 0;
            uint8_t tag = 0;
            CN_TRY(ld_key_tag_at(st, st->key_rank, k, &at));
            CN_TRY(ld_vec_get(&st->keytags, at, &tag));
            if (tag == 0) {
                tag = key.tag == FMT_TAG_FALSE ? FMT_TAG_TRUE : ld_value_tag(&key);
                CN_TRY(ld_vec_put(&st->keytags, at, &tag));
            }
            if (st->rank_map) CN_TRY(ld_rank_add(st, &key));
            CN_TRY(ld_encode_key(st, &key, work, &key_len));
        }
    }
    put_u64le(pay, seq);
    put_u64le(pay + 8, 0);
    put_u64le(pay + LD_NODE_LABELS_AT, st->side_len);
    for (uint32_t i = 0; i < st->n_labels; i++) {
        uint64_t index = 0;
        CN_TRY(ld_vec_get(&st->src_labels, i, &index));
        CN_TRY(ld_append_bytes(st, &index, sizeof index));
    }
    put_u64le(pay + LD_NODE_LABELS_AT + 8, st->side_len);
    // Each name in a label column goes to the names sorter, with its place: the row's sequence and its rank in the row.
    // A cell holds labels joined by ';', as Neo4j's import header :LABEL and our CSV pair export write them; an empty
    // part adds none.
    uint32_t slot = 0;
    for (uint32_t j = 0; j < st->n_dcols; j++) {
        uint32_t column = 0;
        CN_TRY(ld_vec_get(&st->labcols, j, &column));
        val_ref value = {0};
        CN_TRY(ld_cell(st, batch, column + 1, row, &value));
        if (value.tag == FMT_TAG_NULL || (value.tag == FMT_TAG_STRING && value.u.s.len == 0))
            continue;
        if (value.tag != FMT_TAG_STRING)
            return ld_fail(st, CN_ERR_TYPE, "a label column holds strings");
        const uint8_t *text = value.u.s.ptr;
        for (uint64_t at = 0, end = 0; at < value.u.s.len; at = end + 1) {
            end = at;
            while (end < value.u.s.len && text[end] != ';')
                end++;
            if (end == at)
                continue;
            uint8_t place[12];
            put_u64le(place, seq);
            put_u32le(place + 8, slot++);
            CN_TRY(ld_sort_add(st, text + at, (uint32_t)(end - at), st->label_occ++, place, sizeof place));
        }
    }
    put_u64le(pay + LD_NODE_PROPS_AT, st->side_len);
    uint8_t fields[2 * (12 + FMT_INLINE_VALUE_MAX)];
    uint32_t used = 0;
    struct ld_col *chunk = (struct ld_col *)(void *)((uint8_t *)st->cells.ptr + CELLS_CHUNK_AT);
    for (uint32_t first = 0; first < st->n_cols; first += LD_COLS_CHUNK) {
        const uint32_t n = st->n_cols - first < LD_COLS_CHUNK ? st->n_cols - first : LD_COLS_CHUNK;
        CN_TRY(ld_vec_read(&st->cols, first, n, chunk));
        for (uint32_t j = 0; j < n; j++) {
            val_ref value = {0};
            CN_TRY(ld_cell(st, batch, chunk[j].column + 1, row, &value));
            if (value.tag == FMT_TAG_NULL)
                continue;
            if (sizeof fields - used < 12 + FMT_INLINE_VALUE_MAX) {
                CN_TRY(ld_append_bytes(st, fields, used));
                used = 0;
            }
            CN_TRY(encode_field(st, chunk[j].prop, &value, fields + used, &used));
        }
    }
    if (used) CN_TRY(ld_append_bytes(st, fields, used));
    put_u64le(pay + LD_NODE_PROPS_AT + 8, st->side_len);
    CN_TRY(ld_put_var(st, LD_S_NROWS, work, key_len, pay, LD_NODE_DATA_AT));
    st->n_nodes++;
    return CN_OK;
}

cn_status ld_pass_parse(struct ld_state *st)
{
    struct exec_batch *batch = (struct exec_batch *)st->batch.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_stream_open(st, LD_S_NROWS));
        CN_TRY(ld_stream_open(st, LD_S_REJ_TEXT));
        CN_TRY(ld_stream_open(st, LD_S_REJ));
        CN_TRY(ld_sort_open(st, SORT_RECORD_MAX));
        if (st->resume == 0)
            st->cur_source = 0;
        st->sub = 1;
    }
    // A batch that goes on in a relationship source has read every node source.
    if (st->resume == LD_RELS)
        return ld_stream_seal(st, LD_S_NROWS);
    for (;;) {
        if (st->resume == LD_NODES) {
            CN_TRY(ld_batch_resume(st, LD_NODES));
            batch = (struct exec_batch *)st->batch.ptr;
            st->at = 0;
            st->sub = P_LABELS;
        } else if (!st->source_open) {
            uint32_t index = 0;
            CN_TRY(ld_next_source(st, LD_NODES, &index));
            if (index == st->spec.n_sources) {
                CN_TRY(ld_stream_seal(st, LD_S_NROWS));
                return CN_OK;
            }
            st->src_index = index;
            st->cur_source = index + 1;
            CN_TRY(ld_node_source_begin(st, index));
            st->sub = P_BATCH;
        }
        if (st->sub == P_BATCH) {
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
                return ld_fail(st, CN_ERR_ARGUMENT, "the node source's declared columns differ from its header");
            st->at = 0;
            st->sub = P_LABELS;
        }
        if (st->sub == P_LABELS) {
            for (; st->at < st->n_labels; st->at++) {
                cn_slice name = {nullptr, 0};
                CN_TRY(st->src.labels.get(st->src.labels.ctx, st->at, &name));
                uint64_t id = 0, index = 0;
                CN_TRY(ld_intern_name(st, FMT_NAME_LABEL, name, &id));
                CN_TRY(ld_label_index(st, id, &index));
                CN_TRY(ld_vec_put(&st->src_labels, st->at, &index));
            }
            CN_TRY(node_columns(st));
            st->at = 0;
            st->sub = P_COLS;
        }
        if (st->sub == P_COLS) {
            for (; st->at < st->n_cols; st->at++) {
                struct ld_col col = {0};
                CN_TRY(ld_vec_get(&st->cols, st->at, &col));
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
                uint64_t id = 0, index = 0;
                CN_TRY(ld_intern_name(st, FMT_NAME_PROPERTY, name, &id));
                CN_TRY(ld_prop_claim(st, id, st->cur_source, &index));
                col.prop = index;
                CN_TRY(ld_vec_put(&st->cols, st->at, &col));
            }
            st->sub = P_LABEL_SET;
        }
        if (st->sub == P_LABEL_SET) {
            if (st->n_keycols != 0) {
                bool found = false;
                CN_TRY(ld_keylabel_find(st, st->src.key_label, &st->key_rank, &found));
                if (!found)
                    return ld_fail(st, CN_ERR_INTERNAL, "the key label of a node source is not a key label of the load");
                // A created node stores the key columns the key label's node sources store.
                if (st->append || st->rels_early)
                    CN_TRY(ld_key_declare(st));
            }
            st->sub = P_ROWS;
        }
        if (st->sub == P_ROWS) {
            for (;;) {
                if (st->spec.batch_rows != 0 && st->rows_read == st->spec.batch_rows) {
                    return ld_batch_cut(st, LD_S_NROWS);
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
                CN_TRY(parse_row(st, batch, st->batch_row));
                st->batch_row++;
                st->rows_read++;
            }
            ld_source_close(st);
        }
    }
}
