/* Names and label or property sets: one request each, interned at the latest committed state through the statement. The
 * load's label and property tables are kept here too, each id once. */
#include <string.h>

#include "ld_internal.h"

cn_status ld_intern_name(struct ld_state *st, uint8_t kind, cn_slice name, uint64_t *id)
{
    if (!st->wait_armed)
        memset(&st->wst, 0, sizeof st->wst);
    const val_ref value = {.tag = FMT_TAG_STRING, .u.s = name};
    const cn_status status =
        store_intern_n(st->exec->txn, &st->wst, &st->wait, FMT_KS_NAMES, kind, 0, 0, &value, 1, id);
    st->wait_armed = status == CN_WAIT;
    return status;
}

cn_status ld_intern_set(struct ld_state *st, uint8_t kind, const uint64_t *ids, uint32_t n, uint64_t *set)
{
    if (!st->wait_armed)
        memset(&st->wst, 0, sizeof st->wst);
    const cn_status status = store_intern_set(st->exec->txn, &st->wst, &st->wait, kind, ids, n, set);
    st->wait_armed = status == CN_WAIT;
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
        if (prop.id == id)
            at = i;
    }
    if (at == st->n_props) {
        CN_TRY(ld_vec_put(&st->props, at, &(struct ld_prop){.id = id}));
        st->n_props++;
    }
    struct ld_prop prop = {0};
    CN_TRY(ld_vec_get(&st->props, at, &prop));
    if (prop.source == source)
        return ld_fail(st, CN_ERR_ARGUMENT, "two columns of the node source name one property");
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

/* The bytes order of the sorters and the streams: memcmp, then length. */
static int name_order(const uint8_t *a, uint32_t alen, const uint8_t *b, uint32_t blen)
{
    const uint32_t n = alen < blen ? alen : blen;
    const int c = n == 0 ? 0 : memcmp(a, b, n);
    if (c != 0)
        return c;
    return alen < blen ? -1 : alen > blen;
}

static uint32_t get_u32be(const uint8_t *at)
{
    return (uint32_t)at[0] << 24 | (uint32_t)at[1] << 16 | (uint32_t)at[2] << 8 | at[3];
}

static void put_u32be(uint8_t *at, uint32_t value)
{
    for (uint32_t i = 0; i < 4; i++)
        at[i] = (uint8_t)(value >> (24 - 8 * i));
}

/* The distinct name at idx for the batch: read from NAMES, restarting at idx 0 (a wait reads the entries again). */
static cn_status names_entry(void *ctx, uint64_t idx, val_ref *val)
{
    struct ld_state *st = ctx;
    if (idx == 0)
        CN_TRY(ld_reader_rewind(st, 1));
    uint32_t klen = 0, plen = 0;
    CN_TRY(ld_read_var(st, 1, st->work.ptr, &klen, st->pay.ptr, &plen, SORT_RECORD_MAX, 0));
    val->tag = FMT_TAG_STRING;
    val->u.s = (cn_slice){st->work.ptr, klen};
    return CN_OK;
}

/* The id of the distinct name at idx; the store may give it more than once, so it is kept by its index. */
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
        if (eof)
            break;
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
        if (status == CN_EOF)
            break;
        CN_TRY(status);
        // The distinct names come in the same order: the next one until it reaches this occurrence's name.
        while (!st->have_u || name_order(aux, st->ulen, work, klen) < 0) {
            uint32_t ulen = 0, unused = 0;
            const cn_status next = ld_read_var(st, 1, aux, &ulen, pay, &unused, SORT_RECORD_MAX, 0);
            if (next == CN_EOF)
                return CN_ERR_CORRUPT_TEMP;
            CN_TRY(next);
            st->ulen = ulen;
            st->have_u = true;
            st->uidx++;
        }
        if (name_order(aux, st->ulen, work, klen) != 0)
            return CN_ERR_CORRUPT_TEMP;
        uint64_t id = 0;
        CN_TRY(ld_vec_get(&st->name_ids, st->uidx - 1, &id));
        uint8_t key[12], value[8];
        put_u64be(key, get_u64le(pay));
        put_u32be(key + 8, get_u32le(pay + 8));
        put_u64le(value, id);
        CN_TRY(ld_put_var(st, LD_S_IDS, key, sizeof key, value, sizeof value));
    }
    ld_reader_close(st, 0);
    ld_reader_close(st, 1);
    ld_stream_drop(st, LD_S_OCC);
    ld_stream_drop(st, LD_S_NAMES);
    return ld_stream_seal(st, LD_S_IDS);
}

/* The occurrences of the names of a kind, joined with their ids, in four steps, each one a call (CN_WAIT only in the
 * batch): ld_names_split; the distinct names interned in one batch in byte order; ld_names_join; IDS sorted by its key. */
cn_status ld_pass_names(struct ld_state *st, uint8_t kind)
{
    if (st->sub == 0) {
        CN_TRY(ld_names_split(st));
        st->sub = 1;
    }
    if (st->sub == 1) {
        if (st->n_names != 0) {
            if (!st->wait_armed)
                memset(&st->wst, 0, sizeof st->wst);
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
    if (klen != 12 || plen != 8)
        return CN_ERR_CORRUPT_TEMP;
    st->ids_seq = get_u64be(key);
    st->ids_slot = get_u32be(key + 8);
    st->ids_id = get_u64le(value);
    st->have_ids = true;
    return CN_OK;
}
