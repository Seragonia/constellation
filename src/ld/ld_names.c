/* Names and label or property sets: one request each, interned at the latest committed state through the statement. The
 * label and property tables of the load are also kept here, with each id once. */
#include <string.h>

#include "ld_internal.h"

cn_status ld_text_build(struct run_ctx *run, const uint8_t *bytes, struct val_items *items, bool key, uint64_t len,
                        val_ref *value)
{
    struct val_builder builder;
    uint8_t piece[512];
    cn_status status = val_builder_init(&builder, run, FMT_TAG_STRING);
    if (status == CN_OK && bytes != nullptr) status = val_builder_append(&builder, (cn_slice){bytes, len});
    for (uint64_t off = 0; status == CN_OK && bytes == nullptr && off < len;) {
        uint32_t n = 0;
        status = items == nullptr
                     ? CN_ERR_INTERNAL
                     : val_items_read(items, key, off, piece,
                                      len - off < sizeof piece ? (uint32_t)(len - off) : (uint32_t)sizeof piece, &n);
        if (status == CN_OK && n == 0) status = CN_ERR_INTERNAL;
        if (status == CN_OK) status = val_builder_append(&builder, (cn_slice){piece, n});
        off += n;
    }
    if (status == CN_OK) status = val_builder_finish(&builder, value);
    val_builder_close(&builder);
    CN_TRY(status);
    if (value->tag != FMT_TAG_LOB_REF) return CN_ERR_INTERNAL;
    return CN_OK;
}

static bool text_long(cn_slice text)
{
    return text.len > LD_TEXT_SHORT_MAX;
}

void ld_text_value(cn_slice text, uint8_t tag, val_ref *out)
{
    if (!text_long(text)) {
        *out = (val_ref){.tag = tag, .u.s = text};
        return;
    }
    lob_loc loc;
    memcpy(&loc, text.ptr, sizeof loc);
    // A string and an IRI hold the same content bytes.
    loc.lob.inner_tag = tag;
    *out = (val_ref){.tag = FMT_TAG_LOB_REF};
    memcpy(out->u.raw, &loc, sizeof loc);
}

uint8_t ld_value_tag(const val_ref *value)
{
    return value->tag == FMT_TAG_LOB_REF ? ((const lob_loc *)(const void *)value->u.raw)->lob.inner_tag : value->tag;
}

cn_status ld_text_src(struct run_ctx *run, const cn_slice *text, struct val_reader *reader, struct base_src *out)
{
    if (!text_long(*text)) {
        *out = base_src_slice(text);
        return CN_OK;
    }
    val_ref value;
    ld_text_value(*text, FMT_TAG_STRING, &value);
    return val_src_open(out, reader, &value, run);
}

/* want bytes of a text from off: a short text's own bytes, or a long text's through its source. */
static cn_status text_fill(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t want)
{
    for (uint32_t got = 0; got < want;) {
        uint32_t n = 0;
        CN_TRY(src->read_at(src, off + got, dst + got, want - got, &n));
        if (n == 0) return CN_ERR_INTERNAL;
        got += n;
    }
    return CN_OK;
}

cn_status ld_text_order(struct run_ctx *run, cn_slice a, cn_slice b, int *order)
{
    const uint64_t n = a.len < b.len ? a.len : b.len;
    int c = 0;
    if (!text_long(a) && !text_long(b)) {
        c = n == 0 ? 0 : memcmp(a.ptr, b.ptr, (size_t)n);
    } else {
        struct val_reader ra, rb;
        struct base_src sa, sb;
        CN_TRY(ld_text_src(run, &a, &ra, &sa));
        CN_TRY(ld_text_src(run, &b, &rb, &sb));
        uint8_t pa[256], pb[256];
        for (uint64_t off = 0; off < n && c == 0; off += sizeof pa) {
            const uint32_t step = n - off < sizeof pa ? (uint32_t)(n - off) : (uint32_t)sizeof pa;
            CN_TRY(text_fill(&sa, off, pa, step));
            CN_TRY(text_fill(&sb, off, pb, step));
            c = memcmp(pa, pb, step);
        }
    }
    *order = c != 0 ? (c < 0 ? -1 : 1) : a.len < b.len ? -1 : a.len > b.len;
    return CN_OK;
}

cn_status ld_text_head(struct run_ctx *run, cn_slice text, uint8_t *out, uint32_t cap, uint32_t *n)
{
    *n = text.len < cap ? (uint32_t)text.len : cap;
    struct val_reader reader;
    struct base_src src;
    CN_TRY(ld_text_src(run, &text, &reader, &src));
    return text_fill(&src, 0, out, *n);
}

cn_status ld_intern_name(struct ld_state *st, uint8_t kind, cn_slice name, uint64_t *id)
{
    if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
    val_ref value;
    ld_text_value(name, FMT_TAG_STRING, &value);
    const cn_status status =
        store_intern_n(st->exec->txn, &st->wst, &st->wait, FMT_KS_NAMES, kind, 0, 0, &value, 1, id);
    st->wait_armed = status == CN_WAIT;
    return status;
}

static cn_status read_id(void *ctx, uint64_t index, uint64_t *id)
{
    return ld_vec_get(ctx, index, id);
}

cn_status ld_intern_set(struct ld_state *st, uint8_t kind, uint32_t n, struct ld_set_cache *cache)
{
    struct ld_vec *v = kind == FMT_NAME_LABEL_SET ? &st->label_ids : &st->prop_ids;
    const bool cacheable = n <= LD_SET_CACHE_MAX;
    if (cacheable) {
        uint64_t ids[LD_SET_CACHE_MAX];
        CN_TRY(ld_vec_read(v, 0, n, ids));
        if (cache->held && cache->n == n && memcmp(ids, cache->ids, n * sizeof *ids) == 0) return CN_OK;
        memcpy(cache->ids, ids, n * sizeof *ids);
        cache->n = n;
    }
    cache->held = false;
    if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
    const cn_status status =
        cacheable ? store_intern_set(st->exec->txn, &st->wst, &st->wait, kind, cache->ids, n, &cache->set)
                  : store_intern_set_each(st->exec->txn, &st->wst, &st->wait, kind, n, read_id, v, &cache->set);
    st->wait_armed = status == CN_WAIT;
    cache->held = status == CN_OK && cacheable;
    return status;
}

cn_status ld_label_index(struct ld_state *st, uint64_t id, uint64_t *index)
{
    for (uint64_t i = 0; i < st->n_glabels; i++) {
        struct ld_count lab = {0};
        CN_TRY(ld_vec_get(&st->labels, i, &lab));
        if (lab.id == id) {
            *index = i;
            return CN_OK;
        }
    }
    CN_TRY(ld_vec_put(&st->labels, st->n_glabels, &(struct ld_count){.id = id}));
    *index = st->n_glabels++;
    return CN_OK;
}

cn_status ld_prop_claim(struct ld_state *st, uint64_t id, uint64_t source, uint64_t *index)
{
    uint64_t at = st->n_props;
    for (uint64_t i = 0; i < st->n_props && at == st->n_props; i++) {
        struct ld_prop prop = {0};
        CN_TRY(ld_vec_get(&st->props, i, &prop));
        if (prop.id == id) at = i;
    }
    if (at == st->n_props) {
        CN_TRY(ld_vec_put(&st->props, at, &(struct ld_prop){.id = id}));
        st->n_props++;
    }
    struct ld_prop prop = {0};
    CN_TRY(ld_vec_get(&st->props, at, &prop));
    if (prop.source == source) return ld_fail(st, CN_ERR_ARGUMENT, "two columns of the node source name one property");
    prop.source = source;
    CN_TRY(ld_vec_put(&st->props, at, &prop));
    *index = at;
    return CN_OK;
}

cn_status ld_prop_index(struct ld_state *st, uint64_t id, uint64_t *index)
{
    for (uint64_t i = 0; i < st->n_props; i++) {
        struct ld_prop prop = {0};
        CN_TRY(ld_vec_get(&st->props, i, &prop));
        if (prop.id == id) {
            *index = i;
            return CN_OK;
        }
    }
    CN_TRY(ld_vec_put(&st->props, st->n_props, &(struct ld_prop){.id = id}));
    *index = st->n_props++;
    return CN_OK;
}

static cn_status name_add(struct ld_state *st, const uint8_t *name, uint64_t len, bool label, uint64_t seq,
                          uint32_t *slot)
{
    if (len == 0) return CN_OK;
    uint8_t place[12];
    if (len > LD_CELL_NAME_MAX)
        return ld_fail(st, CN_ERR_IMPORT_LIMIT, "a name in a label or type column is longer than 65,508 bytes");
    base_put_le64(place, seq);
    base_put_le32(place + 8, (*slot)++);
    return ld_sort_add(st, name, (uint32_t)len, label ? st->label_occ++ : seq, place, sizeof place);
}

cn_status ld_names_cell(struct ld_state *st, const val_ref *value, bool labels, uint64_t seq, uint32_t *slot)
{
    const bool large = value->tag == FMT_TAG_LOB_REF;
    uint8_t *buf = st->aux.ptr;
    const uint8_t *text = large ? buf : value->u.s.ptr;
    uint64_t len = large ? 0 : value->u.s.len;
    struct val_reader reader;
    if (large) CN_TRY(val_reader_open(&reader, value, &st->exec->run));
    for (;;) {
        bool end = !large;
        if (large) {
            uint32_t got = 0;
            const cn_status status = val_reader_read(&reader, buf + len, MEM_SLAB_BYTES - (uint32_t)len, &got);
            end = status == CN_EOF;
            if (!end) CN_TRY(status);
            len += got;
        }
        uint64_t at = 0;
        for (uint64_t i = 0; labels && i < len; i++) {
            if (text[i] != ';') continue;
            CN_TRY(name_add(st, text + at, i - at, true, seq, slot));
            at = i + 1;
        }
        // The rest is a whole name at the end, or one already too long.
        if (end || len - at > LD_CELL_NAME_MAX) return name_add(st, text + at, len - at, labels, seq, slot);
        len -= at;
        memmove(buf, buf + at, (size_t)len);
    }
}

/* The byte order of the sorters and the streams: memcmp, then length. */
static int name_order(const uint8_t *a, uint32_t alen, const uint8_t *b, uint32_t blen)
{
    const uint32_t n = alen < blen ? alen : blen;
    const int c = n == 0 ? 0 : memcmp(a, b, n);
    if (c != 0) return c;
    return alen < blen ? -1 : alen > blen;
}

/* The distinct name at idx for the batch: read from NAMES, restarting at idx 0 (a wait reads the entries again). */
static cn_status names_entry(void *ctx, uint64_t idx, val_ref *val)
{
    struct ld_state *st = ctx;
    if (idx == 0) CN_TRY(ld_reader_rewind(st, 1));
    uint32_t klen = 0, plen = 0;
    CN_TRY(ld_read_var(st, 1, st->work.ptr, &klen, st->pay.ptr, &plen, SORT_RECORD_MAX, 0));
    val->tag = FMT_TAG_STRING;
    val->u.s = (cn_slice){st->work.ptr, klen};
    return CN_OK;
}

/* The id of the distinct name at idx. The store may give it more than once, so it is kept by its index. */
static cn_status names_id(void *ctx, uint64_t idx, uint64_t id)
{
    return ld_vec_put(&((struct ld_state *)ctx)->name_ids, idx, &id);
}

cn_status ld_names_split(struct ld_state *st)
{
    uint8_t *pay = st->pay.ptr;
    uint8_t *aux = st->aux.ptr;
    CN_TRY(ld_sort_finish(st));
    CN_TRY(ld_stream_open(st, LD_S_NAMES));
    CN_TRY(ld_stream_open(st, LD_S_OCC));
    bool have_prev = false;
    uint32_t prev_len = 0;
    st->n_names = 0;
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        bool eof = false;
        CN_TRY(ld_sort_next(st, &key, &payload, &eof));
        if (eof) break;
        if (!have_prev || name_order(aux, prev_len, key.ptr, (uint32_t)key.len) != 0) {
            CN_TRY(ld_put_var(st, LD_S_NAMES, key.ptr, (uint32_t)key.len, pay, 0));
            memcpy(aux, key.ptr, key.len);
            prev_len = (uint32_t)key.len;
            have_prev = true;
            st->n_names++;
        }
        CN_TRY(ld_put_var(st, LD_S_OCC, key.ptr, (uint32_t)key.len, payload.ptr, (uint32_t)payload.len));
    }
    ld_sort_close(st);
    CN_TRY(ld_stream_seal(st, LD_S_NAMES));
    CN_TRY(ld_stream_seal(st, LD_S_OCC));
    return ld_reader_open(st, 1, LD_S_NAMES);
}

cn_status ld_names_join(struct ld_state *st)
{
    uint8_t *work = st->work.ptr;
    uint8_t *pay = st->pay.ptr;
    uint8_t *aux = st->aux.ptr;
    CN_TRY(ld_reader_rewind(st, 1));
    CN_TRY(ld_reader_open(st, 0, LD_S_OCC));
    CN_TRY(ld_stream_open(st, LD_S_IDS));
    st->have_u = false;
    st->uidx = 0;
    for (;;) {
        uint32_t klen = 0, plen = 0;
        const cn_status status = ld_read_var(st, 0, work, &klen, pay, &plen, SORT_RECORD_MAX, 12);
        if (status == CN_EOF) break;
        CN_TRY(status);
        // The distinct names come in the same order, so the next one is read until it reaches the name of this
        // occurrence.
        while (!st->have_u || name_order(aux, st->ulen, work, klen) < 0) {
            uint32_t ulen = 0, unused = 0;
            const cn_status next = ld_read_var(st, 1, aux, &ulen, pay, &unused, SORT_RECORD_MAX, 0);
            if (next == CN_EOF) return CN_ERR_CORRUPT_TEMP;
            CN_TRY(next);
            st->ulen = ulen;
            st->have_u = true;
            st->uidx++;
        }
        if (name_order(aux, st->ulen, work, klen) != 0) return CN_ERR_CORRUPT_TEMP;
        uint64_t id = 0;
        CN_TRY(ld_vec_get(&st->name_ids, st->uidx - 1, &id));
        uint8_t key[12], value[8];
        base_put_be64(key, base_le64(pay));
        base_put_be32(key + 8, base_le32(pay + 8));
        base_put_le64(value, id);
        CN_TRY(ld_put_var(st, LD_S_IDS, key, sizeof key, value, sizeof value));
    }
    ld_reader_close(st, 0);
    ld_reader_close(st, 1);
    ld_stream_drop(st, LD_S_OCC);
    ld_stream_drop(st, LD_S_NAMES);
    return ld_stream_seal(st, LD_S_IDS);
}

/* Joins the occurrences of the names of a kind with their ids, in four steps of one call each (CN_WAIT only in the
 * batch): ld_names_split; the distinct names interned in one batch, in byte order; ld_names_join; IDS sorted by its
 * key. */
cn_status ld_pass_names(struct ld_state *st, uint8_t kind)
{
    if (st->sub == 0) {
        CN_TRY(ld_names_split(st));
        st->sub = 1;
    }
    if (st->sub == 1) {
        if (st->n_names != 0) {
            if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
            const cn_status status = store_intern_each(st->exec->txn, &st->wst, &st->wait, FMT_KS_NAMES, kind, 0, 0,
                                                       st->n_names, names_entry, names_id, st);
            st->wait_armed = status == CN_WAIT;
            CN_TRY(status);
        }
        st->sub = 2;
    }
    if (st->sub == 2) {
        CN_TRY(ld_names_join(st));
        st->sub = 3;
    }
    if (st->sub == 3)
        CN_TRY(ld_sort_stream(st, LD_S_IDS, kind == FMT_NAME_RTYPE ? LD_S_TIDS_SORTED : LD_S_IDS_SORTED, 12, false));
    return CN_OK;
}

cn_status ld_ids_advance(struct ld_state *st)
{
    uint8_t *key = (uint8_t *)st->cells.ptr;
    uint8_t *value = key + 16;
    uint32_t klen = 0, plen = 0;
    const cn_status status = ld_read_var(st, 1, key, &klen, value, &plen, 16, 8);
    if (status == CN_EOF) {
        st->have_ids = false;
        return CN_OK;
    }
    CN_TRY(status);
    if (klen != 12 || plen != 8) return CN_ERR_CORRUPT_TEMP;
    st->ids_seq = base_be64(key);
    st->ids_slot = base_be32(key + 8);
    st->ids_id = base_le64(value);
    st->have_ids = true;
    return CN_OK;
}
