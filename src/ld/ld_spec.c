/* The shape of the load, checked before any input is read: the kind, columns and names of every source; the key labels
 * of the node sources, kept sorted by name; and the relationship ends, which must name key labels of the load with as
 * many columns as their key has. The functions that open the inputs, one source at a time, follow the parse passes. */
#include <string.h>

#include "ld_internal.h"

cn_status ld_keylabel_find(struct ld_state *st, cn_slice name, uint64_t *index, bool *found)
{
    uint64_t lo = 0, hi = st->n_keylabels;
    *found = false;
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        struct ld_keylabel entry = {0};
        CN_TRY(ld_vec_get(&st->keylabels, mid, &entry));
        int c = 0;
        CN_TRY(ld_text_order(&st->exec->run, entry.name, name, &c));
        if (c == 0) {
            *found = true;
            *index = mid;
            return CN_OK;
        }
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    *index = lo;
    return CN_OK;
}

/* Adds a key label, or checks that its sources name keys with the same column count. */
static cn_status keylabel_add(struct ld_state *st, cn_slice name, uint64_t arity)
{
    uint64_t at = 0;
    bool found = false;
    CN_TRY(ld_keylabel_find(st, name, &at, &found));
    if (found) {
        struct ld_keylabel entry = {0};
        CN_TRY(ld_vec_get(&st->keylabels, at, &entry));
        if (entry.arity != arity)
            return ld_fail(st, CN_ERR_ARGUMENT,
                           "the node sources of one key label name keys of different column counts");
        return CN_OK;
    }
    for (uint64_t i = st->n_keylabels; i > at; i--) {
        struct ld_keylabel entry = {0};
        CN_TRY(ld_vec_get(&st->keylabels, i - 1, &entry));
        CN_TRY(ld_vec_put(&st->keylabels, i, &entry));
    }
    CN_TRY(
        ld_vec_put(&st->keylabels, at, &(struct ld_keylabel){.name = name, .arity = arity, .tags_at = st->n_keytags}));
    st->n_keylabels++;
    const uint8_t none = 0;
    for (uint64_t k = 0; k < arity; k++) CN_TRY(ld_vec_put(&st->keytags, st->n_keytags++, &none));
    return CN_OK;
}

cn_status ld_key_tag_at(struct ld_state *st, uint64_t rank, uint32_t k, uint64_t *at)
{
    struct ld_keylabel entry = {0};
    CN_TRY(ld_vec_get(&st->keylabels, rank, &entry));
    *at = entry.tags_at + k;
    return CN_OK;
}

/* node source: columns (properties and key columns), key label among labels, and column count of
 * the key label. */
static cn_status check_node(struct ld_state *st, const struct ld_source *src)
{
    uint64_t keys = 0;
    for (uint32_t i = 0; i < src->n_columns; i++) {
        struct ld_column lc = {0};
        CN_TRY(src->column(src->column_ctx, i, &lc));
        switch (lc.role) {
        case LD_COL_SKIP:
        case LD_COL_PROPERTY: break;
        case LD_COL_KEY: keys++; break;
        case LD_COL_LABEL: break;
        default: return ld_fail(st, CN_ERR_ARGUMENT, "a node source column is a key, a property or a label column");
        }
    }
    if (src->key_label.len == 0) {
        if (keys != 0) return ld_fail(st, CN_ERR_ARGUMENT, "a node source names key columns but no key label");
        return CN_OK;
    }
    if (keys == 0) return ld_fail(st, CN_ERR_ARGUMENT, "a node source names a key column");
    bool named = false;
    for (uint64_t i = 0; i < src->labels.n && !named; i++) {
        cn_slice name = {nullptr, 0};
        CN_TRY(src->labels.get(src->labels.ctx, i, &name));
        int c = 0;
        CN_TRY(ld_text_order(&st->exec->run, name, src->key_label, &c));
        named = c == 0;
    }
    if (!named) return ld_fail(st, CN_ERR_ARGUMENT, "the key label is not one of the node source's labels");
    return keylabel_add(st, src->key_label, keys);
}

/* A relationship source: its type and its ends, which name key labels of the load with as many columns as their
 * keys. */
static cn_status check_rel(struct ld_state *st, const struct ld_source *src)
{
    if (src->options == nullptr || src->column == nullptr || src->n_columns == 0)
        return ld_fail(st, CN_ERR_ARGUMENT, "a relationship source names its columns");
    if (src->src_label.len == 0 || src->dst_label.len == 0)
        return ld_fail(st, CN_ERR_ARGUMENT, "a relationship source names the key label of each end");
    uint64_t src_keys = 0, dst_keys = 0, types = 0;
    for (uint32_t i = 0; i < src->n_columns; i++) {
        struct ld_column lc = {0};
        CN_TRY(src->column(src->column_ctx, i, &lc));
        switch (lc.role) {
        case LD_COL_SKIP:
        case LD_COL_PROPERTY: break;
        case LD_COL_SRC_KEY: src_keys++; break;
        case LD_COL_DST_KEY: dst_keys++; break;
        case LD_COL_TYPE: types++; break;
        default:
            return ld_fail(st, CN_ERR_ARGUMENT, "a relationship source column is a key, a property or its type column");
        }
    }
    // The type is either a constant of the source or its only type column.
    if (types > 1 || (src->type.len != 0) == (types != 0))
        return ld_fail(st, CN_ERR_ARGUMENT, "a relationship source names its type, as a constant or as one column");
    if (src_keys == 0 || dst_keys == 0)
        return ld_fail(st, CN_ERR_ARGUMENT, "a relationship source names its source and target columns");
    const cn_slice ends[2] = {src->src_label, src->dst_label};
    const uint64_t counts[2] = {src_keys, dst_keys};
    for (uint32_t end = 0; end < 2; end++) {
        uint64_t rank = 0;
        bool found = false;
        CN_TRY(ld_keylabel_find(st, ends[end], &rank, &found));
        if (!found) {
            // No node source names this key label, so its keys miss every end, and the rows report a missing end.
            CN_TRY(keylabel_add(st, ends[end], counts[end]));
            continue;
        }
        struct ld_keylabel entry = {0};
        CN_TRY(ld_vec_get(&st->keylabels, rank, &entry));
        if (entry.arity != counts[end])
            return ld_fail(st, CN_ERR_ARGUMENT, "a relationship end names as many columns as its key label has");
    }
    return CN_OK;
}

cn_status ld_spec_check(struct ld_state *st)
{
    const struct ld_spec *spec = &st->spec;
    if (spec->n_sources == 0 || spec->source == nullptr) return CN_ERR_ARGUMENT;
    for (uint32_t i = 0; i < spec->n_sources; i++) {
        struct ld_source src = {0};
        CN_TRY(spec->source(spec->ctx, i, &src));
        if (src.options == nullptr || (src.kind != LD_QUADS && src.column == nullptr)) return CN_ERR_ARGUMENT;
        if (src.input == nullptr && src.path.len == 0) return CN_ERR_ARGUMENT;
        if (src.kind == LD_NODES) {
            CN_TRY(check_node(st, &src));
        } else if (src.kind == LD_QUADS) {
            // The reader's columns are the quad's terms.
            if (src.format != IO_FMT_NTRIPLES && src.format != IO_FMT_NQUADS && src.format != IO_FMT_TURTLE &&
                src.format != IO_FMT_TRIG && src.format != IO_FMT_RDFXML && src.format != IO_FMT_JSONLD)
                return ld_fail(st, CN_ERR_ARGUMENT,
                               "a quad source is N-Triples, N-Quads, Turtle, TriG, RDF/XML or JSON-LD");
            st->n_quad_sources++;
        } else if (src.kind != LD_RELS) {
            return CN_ERR_ARGUMENT;
        }
    }
    // The relationship ends are checked once every key label is known.
    for (uint32_t i = 0; i < spec->n_sources; i++) {
        struct ld_source src = {0};
        CN_TRY(spec->source(spec->ctx, i, &src));
        if (src.kind == LD_RELS) {
            CN_TRY(check_rel(st, &src));
            if (!src.type.len) st->rank_map = false;
            st->n_rel_sources++;
        }
    }
    return CN_OK;
}

/* The input of src: its host source or its path, and the reader over it. The first batch of the reader is not read. */
cn_status ld_open_input(struct ld_state *st, const struct ld_source *src)
{
    st->exec->wait = &st->wait;
    if (src->input != nullptr) {
        st->source = *src->input;
    } else {
        CN_TRY(io_source_open_path(st->exec, src->path, &st->file, &st->source));
        st->file_open = true;
    }
    st->source.ordinal = st->src_index;
    st->source_open = true;
    // The rejects of the reader are kept with their sequence (ld_publish.c). The reject limit is what is left of the
    // load's limit.
    st->ropts = *src->options;
    const bool skip = src->options->on_error == IO_ON_ERROR_SKIP || st->spec.on_error == IO_ON_ERROR_SKIP;
    st->ropts.on_error = skip ? IO_ON_ERROR_SKIP : IO_ON_ERROR_STOP;
    st->ropts.reject = &st->rej_sink;
    st->ropts.reject_limit =
        st->reader_rejects < st->spec.reject_limit ? st->spec.reject_limit - st->reader_rejects : 0;
    // A reader that failed to open may still hold its window and arrays; closing it frees them.
    st->reader_open = true;
    return io_reader_open(&st->reader, st->exec, src->format, &st->ropts, &st->source);
}

/* The node source at index: the count of its labels, and its input opened. */
cn_status ld_node_source_begin(struct ld_state *st, uint32_t index)
{
    // A batch that continues in this source keeps its input (ld_job_next).
    if (!st->source_open) {
        CN_TRY(st->spec.source(st->spec.ctx, index, &st->src));
        CN_TRY(ld_open_input(st, &st->src));
    }
    st->n_labels = (uint32_t)st->src.labels.n;
    return CN_OK;
}

/* The relationship source at index: its end ranks, its key and property columns, and its input opened. */
cn_status ld_rel_source_begin(struct ld_state *st, uint32_t index)
{
    const bool going_on = st->source_open;
    if (!going_on) CN_TRY(st->spec.source(st->spec.ctx, index, &st->src));
    const struct ld_source *src = &st->src;
    bool found = false;
    CN_TRY(ld_keylabel_find(st, src->src_label, &st->src_rank, &found));
    if (!found) return ld_fail(st, CN_ERR_INTERNAL, "a relationship end names no key label of the load");
    CN_TRY(ld_keylabel_find(st, src->dst_label, &st->dst_rank, &found));
    if (!found) return ld_fail(st, CN_ERR_INTERNAL, "a relationship end names no key label of the load");
    if (!going_on) CN_TRY(ld_open_input(st, src));
    st->n_keycols = 0;
    st->n_keycols2 = 0;
    st->rel_cols = 0;
    st->type_col = UINT32_MAX;
    for (uint32_t i = 0; i < src->n_columns; i++) {
        struct ld_column lc = {0};
        CN_TRY(src->column(src->column_ctx, i, &lc));
        switch (lc.role) {
        case LD_COL_SRC_KEY: CN_TRY(ld_vec_put(&st->keycols, st->n_keycols++, &i)); break;
        case LD_COL_DST_KEY: CN_TRY(ld_vec_put(&st->keycols2, st->n_keycols2++, &i)); break;
        case LD_COL_TYPE: st->type_col = i; break;
        case LD_COL_PROPERTY: CN_TRY(ld_vec_put(&st->rcols, st->rel_cols++, &(struct ld_rcol){.column = i})); break;
        default: break;
        }
    }
    return CN_OK;
}

cn_status ld_next_source(struct ld_state *st, uint8_t kind, uint32_t *index)
{
    for (uint32_t i = st->cur_source; i < st->spec.n_sources; i++) {
        struct ld_source src = {0};
        CN_TRY(st->spec.source(st->spec.ctx, i, &src));
        if (src.kind == kind) {
            *index = i;
            return CN_OK;
        }
    }
    *index = st->spec.n_sources;
    return CN_OK;
}

cn_status ld_source_next(struct ld_state *st)
{
    struct exec_batch *batch = st->batch.ptr;
    st->exec->wait = &st->wait;
    const cn_status status = io_reader_next(&st->reader, batch);
    if (status != CN_OK && status != CN_EOF) return status;
    st->batch_rows = status == CN_EOF ? 0 : batch->rows;
    st->batch_row = 0;
    return status;
}

cn_status ld_source_first(struct ld_state *st, const char *mismatch)
{
    const cn_status status = ld_source_next(st);
    if (status != CN_EOF) CN_TRY(status);
    struct io_schema schema = {0};
    CN_TRY(io_reader_schema(&st->reader, &schema));
    return schema.n_columns == st->src.n_columns ? CN_OK : ld_fail(st, CN_ERR_ARGUMENT, mismatch);
}

cn_status ld_column_property(struct ld_state *st, uint64_t column, cn_slice *name)
{
    struct ld_column lc = {0};
    CN_TRY(st->src.column(st->src.column_ctx, column, &lc));
    *name = lc.property;
    if (name->len != 0) return CN_OK;
    struct io_schema schema = {0};
    CN_TRY(io_reader_schema(&st->reader, &schema));
    struct io_column header = {0};
    CN_TRY(schema.column(schema.ctx, column, &header));
    *name = header.name;
    return CN_OK;
}

void ld_source_close(struct ld_state *st)
{
    if (st->reader_open) {
        struct io_counts counts = {0};
        io_reader_counts(&st->reader, &counts);
        st->reader_rejects += counts.rows_rejected;
        io_reader_close(&st->reader);
        st->reader_open = false;
    }
    if (st->file_open) {
        st->source.close(st->source.ctx);
        st->file_open = false;
    }
    st->source_open = false;
}
