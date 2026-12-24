/* The parse pass: each row of each node source goes into NROWS in input order, keyed by the rank of its key label and
 * the encodings of its key columns in column order (empty for an unkeyed row). Side ranges point to the labels and the
 * stored properties. The names in the label columns go to the names sorter with the place of the row. */
#include <stdio.h>
#include <string.h>

#include "ld_internal.h"
#include "val.h"

/* The phases of one node source inside the pass: its first batch, its labels, its columns, its label set, and its
 * rows. */
enum : uint32_t { P_BATCH = 2, P_LABELS, P_COLS, P_LABEL_SET, P_ROWS };

/* Encodes a value into a fixed buffer, for val_encode. */
struct encode_sink {
    struct val_sink sink;
    uint8_t *ptr;
    uint32_t len, cap;
    bool full;
};

static cn_status encode_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct encode_sink *out = (struct encode_sink *)(void *)sink;
    // Past the end of the buffer only the length counts, to tell a large value from a record that is full.
    if (out->full || n > out->cap - out->len)
        out->full = true;
    else
        memcpy(out->ptr + out->len, bytes, n);
    out->len = n > UINT32_MAX - out->len ? UINT32_MAX : out->len + n;
    return CN_OK;
}

/* A value of any type whose encoding exceeds FMT_INLINE_VALUE_MAX bytes. Its content goes into a temp large value owned
 * by the loader, and its encoding is the large-value tag and the lob locator of that value. The record carries the
 * reference. The tree build copies the content into the database and releases the temp value. */
static cn_status encode_lob(struct ld_state *st, const val_ref *value, uint8_t *dst, uint32_t cap, uint32_t *len)
{
    if (cap < 1 + sizeof(lob_loc)) return CN_ERR_INTERNAL;
    lob_loc loc;
    if (value->tag == FMT_TAG_LOB_REF) {
        CN_TRY(ld_lob_copy(st, value, &loc));
    } else {
        const bool text = value->tag == FMT_TAG_STRING || value->tag == FMT_TAG_BYTES || value->tag == FMT_TAG_IRI;
        struct val_builder builder;
        cn_status status = text ? val_builder_init(&builder, &st->exec->run, value->tag)
                                : val_builder_init_encoded(&builder, &st->exec->run, value->tag);
        if (status == CN_OK) status = val_builder_append(&builder, value->u.s);
        val_ref out = {0};
        if (status == CN_OK) status = val_builder_finish(&builder, &out);
        val_builder_close(&builder);
        CN_TRY(status);
        if (out.tag != FMT_TAG_LOB_REF) return CN_ERR_INTERNAL;
        memcpy(&loc, out.u.raw, sizeof loc);
    }
    dst[0] = FMT_TAG_LOB_REF;
    memcpy(dst + 1, &loc, sizeof loc);
    *len = 1 + sizeof(lob_loc);
    return CN_OK;
}

/* Encodes one value at dst, in at most cap bytes. A value whose encoding would exceed FMT_INLINE_VALUE_MAX goes to a
 * temp large value (encode_lob). */
cn_status ld_encode_value(struct ld_state *st, const val_ref *value, uint8_t *dst, uint32_t cap, uint32_t *len)
{
    if (value->tag == FMT_TAG_LOB_REF) return encode_lob(st, value, dst, cap, len);
    struct encode_sink sink = {{encode_write}, dst, 0, cap, false};
    cn_status status = val_encode(value, &sink.sink);
    // The bytes fit in a batch cell, but their tag and length can push the encoding over the inline limit.
    if (status == CN_ERR_UNSUPPORTED) return encode_lob(st, value, dst, cap, len);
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
    bool small = !st->ends_early && index < 63;
    uint32_t header = small ? 2 : 12;
    CN_TRY(ld_encode_value(st, value, buf + header, FMT_INLINE_VALUE_MAX, &len));
    if (small) {
        static_assert(FMT_INLINE_VALUE_MAX < 1024);
        buf[0] = (uint8_t)((index << 2) | (len >> 8));
        buf[1] = (uint8_t)len;
    } else if (st->ends_early) {
        base_put_le64(buf, index);
        base_put_le32(buf + 8, len);
    } else {
        base_put_le32(buf, (len << 8) | 255);
        base_put_le64(buf + 4, index);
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
    if (st->ends_early || head[0] == 255) {
        if (end - *at < sizeof head) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(ld_vec_read(&st->side, *at + 2, 10, head + 2));
        *at += sizeof head;
        field->index = base_le64(head + (st->ends_early ? 0 : 4));
        field->len = st->ends_early ? base_le32(head + 8) : base_le32(head) >> 8;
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
    if (out->len == LD_KEY_PREFIX) base_put_le64(out->dst + LD_KEY_PREFIX, start);
    CN_TRY(pc_array_write_run(tails, start, n, bytes));
    base_put_le64(out->dst + LD_KEY_PREFIX + 8, start + n);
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

/* The columns of the current node source: its stored ones (properties, and key columns, which are stored under their
 * names), and its key columns in column order. */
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
            CN_TRY(ld_vec_put(&st->cols, st->n_cols++,
                              &(struct ld_col){.column = i, .key = lc.role == LD_COL_KEY ? st->n_keycols + 1 : 0}));
            if (lc.role == LD_COL_KEY) CN_TRY(ld_vec_put(&st->keycols, st->n_keycols++, &i));
            break;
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
    bool cast = false;
    if (st->n_keycols != 0) {
        base_put_be64(work, st->key_rank);
        key_len = 8;
        val_ref keys[CAT_PROPS_MAX];
        char texts[CAT_PROPS_MAX][32];
        for (uint32_t k = 0; k < st->n_keycols; k++) {
            uint32_t column = 0;
            CN_TRY(ld_vec_get(&st->keycols, k, &column));
            val_ref key = {0};
            CN_TRY(ld_cell(st, batch, column + 1, row, &key));
            if (key.tag == FMT_TAG_NULL) {
                char message[96];
                snprintf(message, sizeof message, "row %llu of source %llu has no key", (unsigned long long)ordinal.u.i,
                         (unsigned long long)st->src_index);
                return ld_fail(st, CN_ERR_CONSTRAINT, message);
            }
            uint8_t before = key.tag;
            CN_TRY(ld_key_cast(st, st->key_rank, k, (uint64_t)ordinal.u.i, &key, texts[k % CAT_PROPS_MAX]));
            cast |= key.tag != before;
            if (st->rank_map) CN_TRY(ld_rank_add(st, &key));
            CN_TRY(ld_encode_key(st, &key, work, &key_len));
            keys[k % CAT_PROPS_MAX] = key;
        }
        if (st->append) CN_TRY(ld_key_probe(st, st->key_rank, keys, st->n_keycols));
    }
    base_put_le64(pay, seq);
    base_put_le64(pay + 8, 0);
    base_put_le64(pay + LD_NODE_LABELS_AT, st->side_len);
    for (uint32_t i = 0; i < st->n_labels; i++) {
        uint64_t index = 0;
        CN_TRY(ld_vec_get(&st->src_labels, i, &index));
        CN_TRY(ld_append_bytes(st, &index, sizeof index));
    }
    base_put_le64(pay + LD_NODE_LABELS_AT + 8, st->side_len);
    // Each name in a label column goes to the names sorter, with its place: the row's sequence and its rank in the row.
    // A cell holds labels joined by ';', as Neo4j's import header :LABEL and our CSV pair export write them; an empty
    // part adds none.
    uint32_t slot = 0;
    for (uint32_t j = 0; j < st->n_dcols; j++) {
        uint32_t column = 0;
        CN_TRY(ld_vec_get(&st->labcols, j, &column));
        val_ref value = {0};
        CN_TRY(ld_cell(st, batch, column + 1, row, &value));
        if (value.tag == FMT_TAG_NULL) continue;
        if (ld_value_tag(&value) != FMT_TAG_STRING) return ld_fail(st, CN_ERR_TYPE, "a label column holds strings");
        CN_TRY(ld_names_cell(st, &value, true, seq, &slot));
    }
    base_put_le64(pay + LD_NODE_PROPS_AT, st->side_len);
    uint8_t fields[2 * (12 + FMT_INLINE_VALUE_MAX)];
    uint32_t used = 0;
    struct ld_col *chunk = (struct ld_col *)(void *)((uint8_t *)st->cells.ptr + CELLS_CHUNK_AT);
    for (uint32_t first = 0; first < st->n_cols; first += LD_COLS_CHUNK) {
        const uint32_t n = st->n_cols - first < LD_COLS_CHUNK ? st->n_cols - first : LD_COLS_CHUNK;
        CN_TRY(ld_vec_read(&st->cols, first, n, chunk));
        for (uint32_t j = 0; j < n; j++) {
            val_ref value = {0};
            CN_TRY(ld_cell(st, batch, chunk[j].column + 1, row, &value));
            if (value.tag == FMT_TAG_NULL) continue;
            char buf[32];
            if (cast && chunk[j].key)
                CN_TRY(ld_key_cast(st, st->key_rank, chunk[j].key - 1, (uint64_t)ordinal.u.i, &value, buf));
            if (sizeof fields - used < 12 + FMT_INLINE_VALUE_MAX) {
                CN_TRY(ld_append_bytes(st, fields, used));
                used = 0;
            }
            CN_TRY(encode_field(st, chunk[j].prop, &value, fields + used, &used));
        }
    }
    if (used) CN_TRY(ld_append_bytes(st, fields, used));
    base_put_le64(pay + LD_NODE_PROPS_AT + 8, st->side_len);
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
        if (st->resume == 0) st->cur_source = 0;
        st->sub = 1;
    }
    // A batch that continues in a relationship source has already read every node source.
    if (st->resume == LD_RELS) return ld_stream_seal(st, LD_S_NROWS);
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
            CN_TRY(ld_source_first(st, "the node source's declared columns differ from its header"));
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
                cn_slice name;
                CN_TRY(ld_column_property(st, col.column, &name));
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
                    return ld_fail(st, CN_ERR_INTERNAL,
                                   "the key label of a node source is not a key label of the load");
                // A created node stores the key columns the key label's node sources store.
                if (st->append || st->ends_early) CN_TRY(ld_key_declare(st));
            }
            st->sub = P_ROWS;
        }
        if (st->sub == P_ROWS) {
            for (;;) {
                if (st->spec.batch_rows != 0 && st->rows_read == st->spec.batch_rows) {
                    return ld_batch_cut(st, LD_S_NROWS);
                }
                if (st->batch_row >= st->batch_rows) {
                    const cn_status status = ld_source_next(st);
                    if (status == CN_EOF) break;
                    CN_TRY(status);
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
