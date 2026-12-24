/* The relationship passes. A relationship row becomes a record keyed by its source key, carrying its sequence, its
 * target key, its type and its properties. A key is the rank of its key label followed by the encodings of its key
 * columns, so the source key is merged with the node keys (KEYS), giving END1; END1 is sorted by target key and merged
 * again, giving END2 keyed by (source key, type, target key, sequence). END2 sorted is the relationship order: the ids
 * are numbered in it, and it feeds KS_OUT, the reverse and type streams, and the property records.
 */
#include <stdio.h>
#include <string.h>

#include "exec_internal.h"
#include "ld_internal.h"

/* The phases of a relationship source inside the pass: its first batch, its type, its properties and its rows. */
enum : uint32_t { R_BATCH = 2, R_TYPE, R_PROPS, R_ROWS };

/* The current KEYS record: its key, in the aux slab, and its node id. */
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
    st->kcur_id = base_le64(id);
    st->have_k = true;
    return CN_OK;
}

/* Whether the node with key is in KEYS; its id in *id. Keys come in ascending order, so the merge only moves forward.
 */
static cn_status keys_find(struct ld_state *st, const uint8_t *key, uint32_t len, bool *found, uint64_t *id)
{
    *found = false;
    while (st->have_k) {
        int order;
        CN_TRY(ld_key_order(st, (cn_slice){st->aux.ptr, st->kcur_len}, (cn_slice){key, len}, &order));
        if (order >= 0) {
            *found = order == 0;
            *id = st->kcur_id;
            break;
        }
        CN_TRY(keys_advance(st));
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

/* The index of id in the vector of counts; id is appended when it is not there yet. */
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

/* A key component borrows buf when it is cast to text. The first node sets the type for the whole label. */
cn_status ld_key_cast(struct ld_state *st, uint64_t rank, uint32_t k, uint64_t ordinal, val_ref *value, char *buf)
{
    uint64_t at = 0;
    uint8_t want = 0;
    CN_TRY(ld_key_tag_at(st, rank, k, &at));
    CN_TRY(ld_vec_get(&st->keytags, at, &want));
    const uint8_t have = value->tag == FMT_TAG_FALSE ? FMT_TAG_TRUE : ld_value_tag(value);
    if (!want && st->src.kind == LD_NODES) return ld_vec_put(&st->keytags, at, &have);
    if (want == 0 || have == want) return CN_OK;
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
    if (n > 0) text = (cn_slice){(const uint8_t *)buf, (uint64_t)n};
    if (text.ptr != nullptr && io_text_cast(want, text, value) == CN_OK) return CN_OK;
    char message[128];
    snprintf(message, sizeof message,
             st->src.kind == LD_NODES
                 ? "node row %llu has a key that does not cast to its key label's type"
                 : "relationship row %llu has an end key that does not cast to its key label's type",
             (unsigned long long)ordinal);
    return ld_fail(st, CN_ERR_CONSTRAINT, message);
}

/* Writes one key of a relationship end into dst: the rank of its label, then the encodings of its columns in column
 * order, read from the batch row. second reads the cells of the target. Returns the length of the key. With missing
 * 'create', the end also goes to ENDS with the values of its columns, which a created node stores; pay is free until
 * the payload of the row is made. */
static cn_status end_key(struct ld_state *st, const struct exec_batch *batch, uint32_t row, uint64_t ordinal,
                         struct ld_vec *columns, uint32_t count, bool second, uint64_t rank, uint8_t *dst,
                         uint32_t *len)
{
    uint8_t *vals = st->pay.ptr;
    base_put_le64(vals, st->side_len);
    base_put_be64(dst, rank);
    uint32_t n = 8;
    val_ref keys[CAT_PROPS_MAX];
    char texts[CAT_PROPS_MAX][32];
    for (uint32_t k = 0; k < count; k++) {
        uint32_t column = 0;
        CN_TRY(ld_vec_get(columns, k, &column));
        val_ref value = {0};
        CN_TRY(second ? ld_cell2(st, batch, column + 1, row, &value) : ld_cell(st, batch, column + 1, row, &value));
        if (value.tag == FMT_TAG_NULL) {
            char message[96];
            snprintf(message, sizeof message, "relationship row %llu has no key at an end",
                     (unsigned long long)ordinal);
            return ld_fail(st, CN_ERR_CONSTRAINT, message);
        }
        CN_TRY(ld_key_cast(st, rank, k, ordinal, &value, texts[k % CAT_PROPS_MAX]));
        if (st->rank_map) {
            uint64_t id;
            CN_TRY(ld_rank_lookup(st, rank, value.u.i, &id));
            if (id == UINT64_MAX && st->spec.missing == LD_MISSING_ERROR) {
                // Matches the order of the merges: the source merge before the target merge, then label, key and input
                // sequence.
                bool first = !st->missing_seq || (!second && !st->missing_from);
                bool smaller = rank < st->missing_rank || (rank == st->missing_rank && value.u.i < st->missing_key);
                if (first || (!second == st->missing_from && smaller)) {
                    st->missing_seq = st->n_positions - 1;
                    st->missing_from = !second;
                    st->missing_rank = rank;
                    st->missing_key = value.u.i;
                }
            }
            base_put_be64(dst, id);
            break;
        }
        CN_TRY(ld_encode_key(st, &value, dst, &n));
        if (st->ends_early) CN_TRY(ld_stage_field(st, k, &value));
        keys[k % CAT_PROPS_MAX] = value;
    }
    if (st->append) CN_TRY(ld_key_probe(st, rank, keys, count));
    *len = n;
    base_put_le64(vals + 8, st->side_len);
    return st->ends_early ? ld_put_var(st, LD_S_ENDS, dst, n, vals, 16) : CN_OK;
}

static void resolved_key(struct ld_state *st, uint64_t src_id, uint64_t type, uint64_t dst_id, uint64_t seq,
                         uint8_t *key)
{
    base_put_be64(key, src_id);
    base_put_be64(key + 8, type);
    base_put_be64(key + 16, dst_id);
    base_put_be64(key + 24, seq);
    if (st->out_ordered) {
        if (st->n_rels && memcmp(st->last_out, key, sizeof st->last_out) > 0) st->out_ordered = false;
        memcpy(st->last_out, key, sizeof st->last_out);
    }
}

static cn_status resolved_row(struct ld_state *st, uint64_t src_id, uint64_t type, uint64_t dst_id, uint64_t seq,
                              const uint8_t *props, uint32_t len)
{
    uint8_t key[32];
    resolved_key(st, src_id, type, dst_id, seq, key);
    CN_TRY(ld_put_var(st, LD_S_END2, key, sizeof key, props, len));
    st->n_rels++;
    return CN_OK;
}

/* One relationship row into the source sorter. Its payload is the sequence, the length of the target key and the key,
 * the id of the type, then the side range of the properties. */
static cn_status parse_rel_row(struct ld_state *st, const struct exec_batch *batch, uint32_t row)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    uint8_t *aux = st->aux.ptr;
    val_ref ordinal = {0};
    CN_TRY(ld_cell(st, batch, 0, row, &ordinal));
    if (ordinal.tag != FMT_TAG_INTEGER)
        return ld_fail(st, CN_ERR_INTERNAL, "the reader gave a row without its ordinal");
    uint64_t seq = 0;
    CN_TRY(ld_seq(st, (uint64_t)ordinal.u.i, &seq));
    uint32_t src_len = 0, dst_len = 0;
    CN_TRY(end_key(st, batch, row, (uint64_t)ordinal.u.i, &st->keycols, st->n_keycols, false, st->src_rank,
                   work + WORK_KEY_AT, &src_len));
    CN_TRY(end_key(st, batch, row, (uint64_t)ordinal.u.i, &st->keycols2, st->n_keycols2, true, st->dst_rank, aux,
                   &dst_len));
    uint8_t *payload = pay;
    base_put_le64(payload, seq);
    base_put_le32(payload + 8, dst_len);
    memcpy(payload + 12, aux, dst_len);
    uint64_t type_id = 0;
    if (st->type_col == UINT32_MAX) {
        struct ld_count type = {0};
        CN_TRY(ld_vec_get(&st->rtypes, st->rel_type_index, &type));
        type_id = type.id;
    } else {
        // The type is the name in the cell, which is joined with its id after the names pass. Until then the
        // placeholder is 0.
        val_ref name = {0};
        CN_TRY(ld_cell(st, batch, st->type_col + 1, row, &name));
        if (name.tag == FMT_TAG_NULL || (name.tag == FMT_TAG_STRING && name.u.s.len == 0)) {
            char message[96];
            snprintf(message, sizeof message, "row %llu of source %llu has no type", (unsigned long long)ordinal.u.i,
                     (unsigned long long)st->src_index);
            return ld_fail(st, CN_ERR_CONSTRAINT, message);
        }
        if (ld_value_tag(&name) != FMT_TAG_STRING) return ld_fail(st, CN_ERR_TYPE, "a type column holds strings");
        uint32_t slot = 0;
        CN_TRY(ld_names_cell(st, &name, false, seq, &slot));
    }
    base_put_le64(payload + 12 + dst_len, type_id);
    const uint32_t pos = 20 + dst_len;
    base_put_le64(payload + pos, st->side_len);
    for (uint32_t k = 0; k < st->rel_cols; k++) {
        struct ld_rcol col = {0};
        CN_TRY(ld_vec_get(&st->rcols, k, &col));
        val_ref value = {0};
        CN_TRY(ld_cell(st, batch, col.column + 1, row, &value));
        if (value.tag == FMT_TAG_NULL) continue;
        CN_TRY(ld_stage_field(st, col.prop, &value));
    }
    base_put_le64(payload + pos + 8, st->side_len);
    if (st->rank_map) {
        uint64_t src = base_be64(work + WORK_KEY_AT), dst = base_be64(aux);
        if (src == UINT64_MAX || dst == UINT64_MAX) {
            bool from = src == UINT64_MAX;
            if (st->spec.missing == LD_MISSING_REJECT) return ld_miss(st, seq, from ? LD_END_SOURCE : LD_END_TARGET);
            return CN_OK;
        }
        CN_TRY(ld_count_at(&st->rtypes, st->rel_type_index));
        return resolved_row(st, src, type_id, dst, seq, payload + pos, 16);
    }
    return ld_put_var(st, LD_S_RROWS, work + WORK_KEY_AT, src_len, payload, pos + 16);
}

enum { EDGE_STRIDE = 256, EDGE_BYTES = 16 };
struct endpoints {
    const uint64_t *values[3], *valid[3];
    struct ld_keylabel labels[2];
    uint8_t *buf;
    uint32_t type, rows;
    bool bad[EXEC_BATCH_ROWS_MAX / EDGE_STRIDE];
};

static void resolve_chunk(void *ctx, uint32_t part)
{
    struct endpoints *e = ctx;
    for (uint32_t r = part * EDGE_STRIDE; r < e->rows && r < (part + 1) * EDGE_STRIDE; r++) {
        uint32_t w = r / 64;
        if (!((e->valid[0][w] & e->valid[1][w] & e->valid[2][w]) & (UINT64_C(1) << (r % 64)))) {
            e->bad[part] = true;
            return;
        }
        uint64_t src = e->values[0][r] - (uint64_t)e->labels[0].first;
        uint64_t dst = e->values[1][r] - (uint64_t)e->labels[1].first;
        if (src >= e->labels[0].count || dst >= e->labels[1].count || e->values[2][r] != e->values[2][0] + r) {
            e->bad[part] = true;
            return;
        }
        uint8_t *row = e->buf + r * EDGE_BYTES;
        base_put_le32(row, __builtin_bswap32((uint32_t)(e->labels[0].base + src)));
        base_put_le32(row + 4, e->type);
        base_put_le32(row + 8, __builtin_bswap32((uint32_t)(e->labels[1].base + dst)));
        base_put_le32(row + 12, 0);
    }
}

/* A null, a gap or a cast sends the batch through the ordinary row parser. */
static cn_status dense_rows(struct ld_state *st, struct exec_batch *batch)
{
    if (!st->rank_map || st->rel_cols || st->type_col != UINT32_MAX) return CN_OK;
    uint32_t col[2];
    struct endpoints e = {.buf = st->work.ptr, .rows = st->batch_rows};
    CN_TRY(ld_vec_get(&st->keycols, 0, &col[0]));
    CN_TRY(ld_vec_get(&st->keycols2, 0, &col[1]));
    for (uint32_t i = 0; i < 2; i++) {
        struct ld_keylabel *label = &e.labels[i];
        CN_TRY(ld_vec_get(&st->keylabels, i ? st->dst_rank : st->src_rank, label));
        if (!exec_col_kind_of(batch, col[i] + 1) || label->base + label->count > UINT32_MAX ||
            label->count - 1 != (uint64_t)label->last - (uint64_t)label->first)
            return CN_OK;
    }
    struct ld_count type;
    CN_TRY(ld_vec_get(&st->rtypes, st->rel_type_index, &type));
    if (type.id > UINT32_MAX) return CN_OK;
    e.type = __builtin_bswap32((uint32_t)type.id);
    for (uint32_t i = 0; i < 3; i++) {
        uint32_t c = i == 2 ? 0 : col[i] + 1;
        if (exec_col_kind_of(batch, c) != EXEC_COL_FIXED8 ||
            (exec_col_flags_of(batch, c) >> EXEC_COL_TAG_SHIFT) != FMT_TAG_INTEGER)
            return CN_OK;
        e.values[i] = exec_col_fixed(batch, c);
        e.valid[i] = exec_col_valid(batch, c);
    }
    if (!(e.valid[2][0] & 1)) return CN_OK;
    static_assert(EXEC_BATCH_ROWS_MAX * EDGE_BYTES <= MEM_SLAB_BYTES);
    uint32_t parts = (e.rows + EDGE_STRIDE - 1) / EDGE_STRIDE;
    sch_parallel(st->exec->sch, parts, resolve_chunk, &e);
    for (uint32_t i = 0; i < parts; i++)
        if (e.bad[i]) return CN_OK;
    uint64_t seq;
    CN_TRY(ld_seq(st, e.values[2][0], &seq));
    st->last_row += e.rows - 1;
    st->n_positions += e.rows - 1;
    for (uint32_t i = 0; st->out_ordered && i < e.rows; i++) {
        uint8_t key[24];
        ld_expand_key(key, e.buf + i * EDGE_BYTES, 12);
        if ((st->n_rels || i) && memcmp(st->last_out, key, sizeof key) > 0) st->out_ordered = false;
        memcpy(st->last_out, key, sizeof key);
    }
    type.count += e.rows;
    CN_TRY(ld_vec_put(&st->rtypes, st->rel_type_index, &type));
    st->n_rels += e.rows;
    st->rows_read += e.rows;
    st->batch_row = e.rows;
    return ld_stream_put(st, LD_S_END2, e.buf, e.rows * EDGE_BYTES);
}

cn_status ld_pass_rel_parse(struct ld_state *st)
{
    struct exec_batch *batch = (struct exec_batch *)st->batch.ptr;
    if (st->sub == 0) {
        if (st->rank_map) CN_TRY(ld_rank_start(st));
        if (st->rank_map) {
            if (st->stream_open[LD_S_KEYS]) ld_stream_drop(st, LD_S_KEYS);
            CN_TRY(ld_stream_open(st, LD_S_END2));
            st->out_ordered = true;
        } else {
            CN_TRY(ld_sort_open(st, SORT_RECORD_MAX));
            CN_TRY(ld_stream_open(st, LD_S_RROWS));
        }
        if (st->ends_early) CN_TRY(ld_stream_open(st, LD_S_ENDS));
        if (st->resume != LD_RELS) st->cur_source = 0;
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
                if (st->rank_map) {
                    if (st->missing_seq)
                        return ld_end_missing(st, st->missing_rank, st->missing_seq,
                                              st->missing_from ? "source" : "target");
                    ld_keymap_release(st);
                    st->keymap_used = true;
                    return ld_stream_seal(st, LD_S_END2);
                }
                CN_TRY(ld_stream_seal(st, LD_S_RROWS));
                if (st->ends_early) CN_TRY(ld_stream_seal(st, LD_S_ENDS));
                return CN_OK;
            }
            st->src_index = index;
            st->cur_source = index + 1;
            CN_TRY(ld_rel_source_begin(st, index));
            st->sub = R_BATCH;
        }
        if (st->sub == R_BATCH) {
            CN_TRY(ld_source_first(st, "a relationship source's declared columns differ from its header"));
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
                cn_slice name;
                CN_TRY(ld_column_property(st, col.column, &name));
                uint64_t id = 0;
                CN_TRY(ld_intern_name(st, FMT_NAME_PROPERTY, name, &id));
                uint32_t p = 0;
                CN_TRY(find_or_add(&st->rprops, &st->rel_props, id, &p));
                struct ld_count prop;
                CN_TRY(ld_vec_get(&st->rprops, p, &prop));
                if (prop.source == st->cur_source)
                    return ld_fail(st, CN_ERR_ARGUMENT, "two columns of the relationship source name one property");
                prop.source = st->cur_source;
                CN_TRY(ld_vec_put(&st->rprops, p, &prop));
                col.prop = p;
                CN_TRY(ld_vec_put(&st->rcols, st->at, &col));
            }
            st->sub = R_ROWS;
        }
        if (st->sub == R_ROWS) {
            for (;;) {
                if (st->spec.batch_rows != 0 && st->rows_read == st->spec.batch_rows) {
                    if (st->ends_early) CN_TRY(ld_stream_seal(st, LD_S_ENDS));
                    return ld_batch_cut(st, LD_S_RROWS);
                }
                if (st->batch_row >= st->batch_rows) {
                    const cn_status status = ld_source_next(st);
                    if (status == CN_EOF) break;
                    CN_TRY(status);
                    continue;
                }
                if (!st->batch_row) CN_TRY(dense_rows(st, batch));
                if (st->batch_row == st->batch_rows) continue;
                CN_TRY(parse_rel_row(st, batch, st->batch_row));
                st->batch_row++;
                st->rows_read++;
            }
            ld_source_close(st);
        }
    }
}

/* A missing end which is not rejected fails the load after the last row, with the end the merges would name: a source
 * before a target, then the smallest key, then the first row. The key of that end stays at the aux slab. */
static cn_status km_miss(struct ld_state *st, const uint8_t *key, uint32_t len, uint64_t seq, uint8_t end)
{
    if (st->spec.missing == LD_MISSING_REJECT) return ld_miss(st, seq, end);
    const bool from = end == LD_END_SOURCE;
    if (st->kcur_len != 0) {
        int order = from ? -1 : 1;
        if (from == st->missing_from)
            CN_TRY(ld_key_order(st, (cn_slice){key, len}, (cn_slice){st->aux.ptr, st->kcur_len}, &order));
        if (order >= 0) return CN_OK;
    }
    memcpy(st->aux.ptr, key, len);
    st->kcur_len = len;
    st->missing_seq = seq;
    st->missing_from = from;
    return CN_OK;
}

static cn_status km_row(struct ld_state *st, const uint8_t *src, uint32_t src_len, const uint8_t *pay, uint32_t plen,
                        uint64_t seq)
{
    const uint32_t dst_len = base_le32(pay + 8);
    const uint32_t props_at = 20 + dst_len;
    bool found = false;
    uint64_t src_id = 0, dst_id = 0;
    CN_TRY(ld_keymap_find(st, src, src_len, &found, &src_id));
    if (!found) return km_miss(st, src, src_len, seq, LD_END_SOURCE);
    CN_TRY(ld_keymap_find(st, pay + 12, dst_len, &found, &dst_id));
    if (!found) return km_miss(st, pay + 12, dst_len, seq, LD_END_TARGET);
    return resolved_row(st, src_id, base_le64(pay + 12 + dst_len), dst_id, seq, pay + props_at, plen - props_at);
}

/* With the key map on, the END2 record of each row is written here, from the map. Otherwise the row goes to the source
 * sorter. */
cn_status ld_pass_rel_join(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        CN_TRY(ld_reader_open(st, 0, LD_S_RROWS));
        CN_TRY(ld_reader_open(st, 1, LD_S_TIDS_SORTED));
        if (st->keymap_on) {
            CN_TRY(ld_stream_open(st, LD_S_END2));
            st->out_ordered = !st->append;
            st->n_rels = 0;
            st->kcur_len = 0;
        } else {
            CN_TRY(ld_key_sort_open(st));
        }
        CN_TRY(ld_ids_advance(st));
        st->sub = 1;
    }
    for (;;) {
        uint32_t klen = 0, plen = 0;
        const cn_status status = ld_read_var(st, 0, work, &klen, pay, &plen, SORT_RECORD_MAX, LD_PAYLOAD_MAX);
        if (status == CN_EOF) break;
        CN_TRY(status);
        const uint64_t seq = base_le64(pay);
        if (st->have_ids && st->ids_seq < seq) return CN_ERR_CORRUPT_TEMP;
        if (st->have_ids && st->ids_seq == seq) {
            uint32_t t = 0;
            CN_TRY(find_or_add(&st->rtypes, &st->rel_types, st->ids_id, &t));
            // The type follows the target key: the sequence (8), the key's length (4) and the key.
            base_put_le64(pay + 12 + base_le32(pay + 8), st->ids_id);
            CN_TRY(ld_ids_advance(st));
        }
        if (st->keymap_on)
            CN_TRY(km_row(st, work, klen, pay, plen, seq));
        else
            CN_TRY(ld_sort_add(st, work, klen, seq, pay, plen));
    }
    const bool via_map = st->keymap_on;
    if (via_map && st->kcur_len != 0)
        return ld_end_missing(st, base_be64(st->aux.ptr), st->missing_seq, st->missing_from ? "source" : "target");
    ld_reader_close(st, 0);
    ld_reader_close(st, 1);
    ld_stream_drop(st, LD_S_RROWS);
    ld_stream_drop(st, LD_S_TIDS_SORTED);
    if (!via_map) return CN_OK;
    ld_keymap_release(st);
    st->keymap_used = true;
    return ld_stream_seal(st, LD_S_END2);
}

/* Writes the sorted relationship rows out as RS: the source key, then the payload. */
cn_status ld_pass_rel_sort_src(struct ld_state *st)
{
    CN_TRY(ld_sort_finish(st));
    CN_TRY(ld_stream_open(st, LD_S_RS));
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        bool eof = false;
        CN_TRY(ld_sort_next(st, &key, &payload, &eof));
        if (eof) break;
        CN_TRY(ld_put_var(st, LD_S_RS, key.ptr, (uint32_t)key.len, payload.ptr, (uint32_t)payload.len));
    }
    ld_sort_close(st);
    return ld_stream_seal(st, LD_S_RS);
}

/* RS merged with KEYS gives END1: (target key; sequence, source id, type, properties). */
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
        const cn_status status =
            ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &plen, SORT_RECORD_MAX, LD_PAYLOAD_MAX);
        if (status == CN_EOF) break;
        CN_TRY(status);
        bool found = false;
        uint64_t src_id = 0;
        CN_TRY(keys_find(st, work + WORK_KEY_AT, klen, &found, &src_id));
        const uint8_t *payload = pay;
        const uint64_t seq = base_le64(payload);
        const uint32_t dst_len = base_le32(payload + 8);
        if (!found) {
            if (st->spec.missing != LD_MISSING_REJECT)
                return ld_end_missing(st, base_be64(work + WORK_KEY_AT), seq, "source");
            CN_TRY(ld_miss(st, seq, LD_END_SOURCE));
            continue;
        }
        // The record: the target key, then its payload (the sequence, the source id, the type and the properties).
        const uint32_t props_len = plen - (20 + dst_len);
        uint8_t head[24], len4[4];
        base_put_le64(head, seq);
        base_put_le64(head + 8, src_id);
        memcpy(head + 16, payload + 12 + dst_len, 8);
        base_put_le32(len4, dst_len);
        CN_TRY(ld_stream_put(st, LD_S_END1, len4, 4));
        CN_TRY(ld_stream_put(st, LD_S_END1, payload + 12, dst_len));
        base_put_le32(len4, 24 + props_len);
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

/* END1, sorted by target key, merged with KEYS gives END2, keyed by (source key, type, target id, sequence), with the
 * properties. */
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
        const cn_status status =
            ld_read_var(st, 0, work + WORK_KEY_AT, &klen, pay, &plen, SORT_RECORD_MAX, LD_PAYLOAD_MAX);
        if (status == CN_EOF) break;
        CN_TRY(status);
        bool found = false;
        uint64_t dst_id = 0;
        CN_TRY(keys_find(st, work + WORK_KEY_AT, klen, &found, &dst_id));
        const uint8_t *payload = pay;
        const uint64_t seq = base_le64(payload), src_id = base_le64(payload + 8), type = base_le64(payload + 16);
        if (!found) {
            if (st->spec.missing != LD_MISSING_REJECT)
                return ld_end_missing(st, base_be64(work + WORK_KEY_AT), seq, "target");
            CN_TRY(ld_miss(st, seq, LD_END_TARGET));
            continue;
        }
        uint8_t key[32];
        base_put_be64(key, src_id);
        base_put_be64(key + 8, type);
        base_put_be64(key + 16, dst_id);
        base_put_be64(key + 24, seq);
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
    if (!st->n_rels) return CN_OK;
    if (st->keymap_used && st->out_ordered) return ld_radix_sort(st, LD_S_END2, 32);
    return ld_sort_stream(st, LD_S_END2, LD_S_END2_SORTED, 32, false);
}

/* A rejected relationship with a missing end. Its record goes to the reject stream now, in the form in which a reader
 * writes a rejected row (ld_reject_text): source ordinal, row, offset (empty, because the batch holds no offset per
 * row), reason, and raw bytes (empty, because the text of the row is not kept). */
cn_status ld_miss(struct ld_state *st, uint64_t seq, uint8_t end)
{
    char line[128];
    uint8_t pos[12];
    CN_TRY(ld_position_at(st, seq, pos));
    const int n =
        snprintf(line, sizeof line, "%u,%llu,,\"%s\",\"\"\n", (unsigned)(base_be64(pos) >> 32),
                 (unsigned long long)base_be64(pos + 4), end == LD_END_TARGET ? "no target node" : "no source node");
    st->missed++;
    return ld_reject_text(st, (const uint8_t *)line, (uint32_t)n);
}

/* KS_OUT from the relationship order: the id of each relationship, counting up from 0, its property set, and the
 * property records. */
cn_status ld_pass_rel_build_out(struct ld_state *st)
{
    if (st->sub == 5) return ld_runs_build(st);
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    if (st->sub == 0) {
        // The ids of a new instance are the first value of its sequence plus the rank in the order.
        CN_TRY(txn_seq_take(st->exec->txn, FMT_SEQ_REL_ID, st->instance, st->n_rels, &st->wait, &st->rel_base));
        st->rel_next = st->rel_base;
        if (!st->sorter_open) CN_TRY(ld_reader_open(st, 0, st->synthetic ? LD_S_END2_SORTED : LD_S_END2));
        st->reuse_edges = st->radix && st->packed[LD_S_END2];
        if (!st->reuse_edges) {
            CN_TRY(ld_stream_open(st, LD_S_IN));
            CN_TRY(ld_stream_open(st, LD_S_RTYPE));
        }
        CN_TRY(ld_stream_open(st, LD_S_EPROPS));
        if (!st->radix) {
            CN_TRY(store_tree_build_open(st->exec->txn, FMT_KS_OUT, st->instance, 0, &st->build));
            st->build_open = true;
        }
        st->rec_loaded = false;
        st->sub = 1;
    }
    for (;;) {
        if (!st->rec_loaded) {
            const cn_status status = ld_build_next(st, 32);
            if (status == CN_EOF) break;
            CN_TRY(status);
            st->cur_id = st->rel_next++;
            if (!st->rec_len) memset(pay, 0, 16);
            st->rec_loaded = true;
            st->sub = 2;
        }
        const uint8_t *payload = pay;
        if (st->sub == 2) {
            // The property ids in ascending order. No properties is the set 0.
            uint32_t n = 0;
            uint64_t pos = base_le64(payload), end = base_le64(payload + 8);
            while (pos < end) {
                struct ld_field field;
                CN_TRY(ld_next_field(st, &pos, end, &field));
                struct ld_count prop = {0};
                CN_TRY(ld_vec_get(&st->rprops, field.index, &prop));
                CN_TRY(ld_vec_put(&st->prop_ids, n++, &prop.id));
            }
            CN_TRY(ld_ids_sort(&st->prop_ids, n));
            st->rel_set_len = n;
            if (n) CN_TRY(ld_intern_set(st, FMT_NAME_PROP_SET, n, &st->rel_set));
            st->sub = 3;
        }
        if (st->sub == 3) {
            // KS_OUT: (source, type, target, id), with the property set as its single column.
            uint8_t key[2 + 8 + 32];
            key[0] = (uint8_t)(FMT_KS_OUT >> 8);
            key[1] = (uint8_t)FMT_KS_OUT;
            base_put_be64(key + 2, st->instance);
            memcpy(key + 10, work + WORK_KEY_AT, 24);
            base_put_be64(key + 34, st->cur_id);
            uint8_t value[8];
            uint64_t set = st->rel_set_len ? st->rel_set.set : 0;
            base_put_le64(value, set);
            if (st->radix)
                ld_radix_out(st, st->cur_id, set);
            else
                CN_TRY(store_tree_build_add(&st->build, &st->wait, (cn_slice){key, sizeof key}, (cn_slice){value, 8},
                                            false));
            st->sub = 4;
        }
        if (st->sub == 4) {
            const uint8_t *out = work + WORK_KEY_AT;
            if (!st->reuse_edges) {
                uint8_t reverse[32];
                memcpy(reverse, out + 16, 8);
                memcpy(reverse + 8, out + 8, 8);
                memcpy(reverse + 16, out, 8);
                base_put_be64(reverse + 24, st->cur_id);
                CN_TRY(ld_put_var(st, LD_S_IN, reverse, 32, nullptr, 0));
                CN_TRY(ld_put_var(st, LD_S_RTYPE, reverse + 8, 24, nullptr, 0));
            }
            // The property records and the counts.
            const uint8_t *type_at = work + WORK_KEY_AT + 8;
            const uint64_t type = base_be64(type_at);
            if (!st->rank_map) CN_TRY(bump(&st->rtypes, st->rel_types, type));
            uint64_t pos = base_le64(pay), end = base_le64(pay + 8);
            while (pos < end) {
                struct ld_field field;
                CN_TRY(ld_next_field(st, &pos, end, &field));
                struct ld_count prop = {0};
                CN_TRY(ld_vec_get(&st->rprops, field.index, &prop));
                CN_TRY(ld_count_at(&st->rprops, field.index));
                const uint32_t enc_len = field.len;
                uint8_t key[16];
                base_put_be64(key, prop.id);
                base_put_be64(key + 8, st->cur_id);
                CN_TRY(ld_put_var(st, LD_S_EPROPS, key, sizeof key, field.bytes, enc_len));
            }
            st->rec_loaded = false;
            st->sub = 2;
        }
    }
    if (st->radix) {
        ld_queue_build(st, FMT_KS_OUT, 4);
    } else {
        CN_TRY(store_tree_build_end(&st->build, &st->wait, &st->refs[4]));
        st->build_open = false;
        if (st->sorter_open)
            ld_sort_close(st);
        else {
            ld_reader_close(st, 0);
            if (!st->synthetic) ld_stream_drop(st, LD_S_END2);
        }
    }
    ld_vec_close(&st->side);
    CN_TRY(ld_stream_seal(st, LD_S_EPROPS));
    if (st->reuse_edges) {
        st->sub = 5;
        return ld_runs_build(st);
    }
    CN_TRY(ld_stream_seal(st, LD_S_IN));
    return ld_stream_seal(st, LD_S_RTYPE);
}

cn_status ld_pass_rel_sort_eprops(struct ld_state *st)
{
    return ld_sort_stream(st, LD_S_EPROPS, LD_S_EPROPS_SORTED, LD_KEY_BYTES, false);
}

cn_status ld_pass_rel_build_eprops(struct ld_state *st)
{
    return ld_build_tree(st, LD_S_EPROPS_SORTED, FMT_KS_EPROP, LD_KEY_BYTES, true, 7);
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
    // With one type, (type, source, id) follows the outgoing order.
    if (st->rel_types == 1) return st->parallel ? ld_radix_sort(st, LD_S_RTYPE, 24) : CN_OK;
    return ld_sort_stream(st, LD_S_RTYPE, LD_S_RTYPE_SORTED, 24, false);
}

cn_status ld_pass_rel_build_rtype(struct ld_state *st)
{
    return ld_build_tree(st, st->synthetic ? LD_S_RTYPE_SORTED : LD_S_RTYPE, FMT_KS_RTYPE, 24, false, 6);
}

struct ld_synthetic ld_test_synthetic;

cn_status ld_synthetic_begin(struct ld_state *st)
{
    const uint64_t nodes = st->result.nodes_loaded + st->result.nodes_created;
    if (st->append || ld_test_synthetic.src >= nodes || ld_test_synthetic.dst >= nodes) return CN_ERR_ARGUMENT;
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

/* Between a single pair of nodes, the relationship order (source, type, target, sequence) is also the reverse order and
 * the type order once numbered. Each run therefore has the same rows: record i is relationship rel_base + i. */
uint32_t ld_synthetic_record(const struct ld_state *st, uint32_t which, uint64_t i, uint8_t *key)
{
    const uint64_t src = st->base_id + ld_test_synthetic.src, dst = st->base_id + ld_test_synthetic.dst;
    if (which == LD_S_END2_SORTED) {
        base_put_be64(key, src);
        base_put_be64(key + 8, st->synth_type);
        base_put_be64(key + 16, dst);
        base_put_be64(key + 24, i);
        return 32;
    }
    if (which == LD_S_IN || which == LD_S_IN_SORTED) {
        base_put_be64(key, dst);
        base_put_be64(key + 8, st->synth_type);
        base_put_be64(key + 16, src);
        base_put_be64(key + 24, st->rel_base + i);
        return 32;
    }
    base_put_be64(key, st->synth_type);
    base_put_be64(key + 8, src);
    base_put_be64(key + 16, st->rel_base + i);
    return 24;
}
