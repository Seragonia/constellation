#include <string.h>

#include "store_internal.h"

/* Inline term ids (06-model.md): top bit 0 is a dictionary id; 10 an integer in [-2^60, 2^60) plus 2^60; 11, the
 * value's tag in bits 61..56 and a payload: 0 for a boolean, days plus 2^55 for a date, UTC seconds plus 2^55 for a
 * datetime with no fraction, offset or zone. */
enum : uint64_t {
    INLINE_INT = 2ULL << 62,
    INLINE_TAGGED = 3ULL << 62,
    INT_BIAS = 1ULL << 60,
    PAYLOAD_BIAS = 1ULL << 55,
    PAYLOAD_MASK = (1ULL << 56) - 1,
};

static int64_t rd_i64(const uint8_t *raw)
{
    uint64_t bits = 0;
    for (uint32_t i = 0; i < 8; i++) bits |= (uint64_t)raw[i] << (8 * i);
    return (int64_t)bits;
}

static void wr_i64(uint8_t *raw, int64_t val)
{
    for (uint32_t i = 0; i < 8; i++) raw[i] = (uint8_t)((uint64_t)val >> (8 * i));
}

static bool biased(int64_t val, uint64_t bias, uint64_t *out)
{
    if (val < -(int64_t)bias || val >= (int64_t)bias) return false;
    *out = (uint64_t)val + bias;
    return true;
}

static bool term_inline(const val_ref *term, uint64_t *id)
{
    uint64_t payload = 0;
    switch (term->tag) {
    case FMT_TAG_INTEGER:
        if (!biased(term->u.i, INT_BIAS, &payload)) return false;
        *id = INLINE_INT | payload;
        return true;
    case FMT_TAG_FALSE:
    case FMT_TAG_TRUE: break;
    case FMT_TAG_DATE:
        if (!biased(rd_i64(term->u.raw), PAYLOAD_BIAS, &payload)) return false;
        break;
    case FMT_TAG_DATETIME: {
        const uint8_t *raw = term->u.raw;
        // Only a whole second in UTC has one lexical form to come back to.
        for (uint32_t i = 8; i < 18; i++)
            if (raw[i] != 0) return false;
        if (!biased(rd_i64(raw), PAYLOAD_BIAS, &payload)) return false;
        break;
    }
    default: return false;
    }
    *id = INLINE_TAGGED | (uint64_t)term->tag << 56 | payload;
    return true;
}

static bool inline_term(uint64_t id, val_ref *out)
{
    *out = (val_ref){0};
    if ((id & INLINE_TAGGED) == INLINE_INT) {
        out->tag = FMT_TAG_INTEGER;
        out->u.i = (int64_t)((id & ((1ULL << 62) - 1)) - INT_BIAS);
        return (id >> 61 & 1) == 0;
    }
    out->tag = (uint8_t)(id >> 56 & 0x3F);
    const uint64_t payload = id & PAYLOAD_MASK;
    switch (out->tag) {
    case FMT_TAG_FALSE:
    case FMT_TAG_TRUE: return payload == 0;
    case FMT_TAG_DATE:
    case FMT_TAG_DATETIME: wr_i64(out->u.raw, (int64_t)(payload - PAYLOAD_BIAS)); return true;
    default: return false;
    }
}

/* Feeds a key component into a scan. */
struct scan_sink {
    struct val_sink sink;
    struct store_scan *scan;
};

static cn_status scan_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    store_scan_emit(((struct scan_sink *)sink)->scan, bytes, n);
    return CN_OK;
}

/* ---- encodings read in pieces ---- */

static uint32_t piece(uint64_t left, uint32_t cap)
{
    return (uint32_t)(left < cap ? left : cap);
}

/* *n bytes of a large value's encoding from off: its tag at 0, then its content, when tagged. */
static cn_status lob_piece(const struct txn_env *env, const lob_loc *loc, bool tagged, uint64_t off, uint8_t *dst,
                           uint32_t want, uint32_t *n)
{
    *n = 0;
    if (tagged && off == 0 && want > 0) {
        dst[0] = loc->lob.inner_tag;
        *n = 1;
    }
    const uint64_t base = tagged ? 1 : 0;
    while (*n < want) {
        uint32_t part = 0;
        CN_TRY(lob_read(env->pool, env->sm, loc, off + *n - base, dst + *n, want - *n, &part));
        if (part == 0) return CN_ERR_CORRUPT_PAGE;
        *n += part;
    }
    return CN_OK;
}

static cn_status enc_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct store_enc *enc = src->ctx;
    const uint32_t want = piece(src->len - off, cap);
    if (enc->loc.lob.len == 0) {
        memcpy(dst, enc->buf + off, want);
        *n = want;
        return CN_OK;
    }
    uint32_t done = 0;
    if (off < enc->head_len) {
        done = enc->head_len - (uint32_t)off < want ? enc->head_len - (uint32_t)off : want;
        memcpy(dst, enc->head + off, done);
    }
    uint32_t got = 0;
    if (done < want)
        CN_TRY(lob_piece(enc->env, &enc->loc, false, off + done - enc->head_len, dst + done, want - done, &got));
    *n = done + got;
    return CN_OK;
}

struct enc_collect {
    struct val_sink sink;
    struct store_enc *enc;
};

static cn_status enc_collect_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct store_enc *enc = ((struct enc_collect *)sink)->enc;
    // val_encode refuses a value past FMT_INLINE_VALUE_MAX encoded bytes before the sink sees a byte.
    if (n > sizeof enc->buf - enc->src.len) return CN_ERR_INTERNAL;
    memcpy(enc->buf + enc->src.len, bytes, n);
    enc->src.len += n;
    return CN_OK;
}

cn_status store_enc_open(const struct txn_env *env, const val_ref *value, struct store_enc *enc)
{
    enc->env = env;
    enc->loc = (lob_loc){0};
    enc->src = (struct base_src){0, enc_read, enc};
    if (value->tag == FMT_TAG_LOB_REF) {
        memcpy(&enc->loc, value->u.raw, sizeof enc->loc);
        if (enc->loc.lob.len == 0) return CN_ERR_ARGUMENT;
        // The content is the encoding after the tag (04-format.md).
        enc->head[0] = enc->loc.lob.inner_tag;
        enc->head_len = 1;
        enc->src.len = enc->head_len + enc->loc.lob.len;
        return CN_OK;
    }
    struct enc_collect sink = {{enc_collect_write}, enc};
    return val_encode(value, &sink.sink);
}

static cn_status vsrc_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct store_vsrc *vsrc = src->ctx;
    const uint32_t want = piece(src->len - off, cap);
    if (vsrc->lob) return lob_piece(vsrc->env, &vsrc->loc, vsrc->tagged, vsrc->skip + off, dst, want, n);
    memcpy(dst, vsrc->val + vsrc->skip + off, want);
    *n = want;
    return CN_OK;
}

cn_status store_vsrc_open(const struct txn_env *env, const uint8_t *val, uint32_t len, bool lob, bool tagged,
                          uint64_t skip, struct store_vsrc *out)
{
    *out = (struct store_vsrc){.env = env, .val = val, .skip = skip, .lob = lob, .tagged = tagged};
    uint64_t total = len;
    if (lob) {
        base_cursor cur = {val, val + len};
        if (!fmt_lob_decode(&cur, &out->loc.lob) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
        out->loc = lob_loc_of(env->pool, env->sm, &out->loc.lob);
        if (tagged && out->loc.lob.len == UINT64_MAX) return CN_ERR_CORRUPT_PAGE;
        total = (tagged ? 1 : 0) + out->loc.lob.len;
    }
    if (skip > total) return CN_ERR_CORRUPT_PAGE;
    out->src = (struct base_src){total - skip, vsrc_read, out};
    return CN_OK;
}

cn_status store_src_same(const struct base_src *lhs, const struct base_src *rhs, bool *same)
{
    *same = false;
    if (lhs->len != rhs->len) return CN_OK;
    uint8_t left[512], right[512];
    for (uint64_t off = 0; off < lhs->len;) {
        const uint32_t n = piece(lhs->len - off, sizeof left);
        CN_TRY(store_src_read(lhs, off, left, n));
        CN_TRY(store_src_read(rhs, off, right, n));
        if (memcmp(left, right, n) != 0) return CN_OK;
        off += n;
    }
    *same = true;
    return CN_OK;
}

/* ---- dictionary lookups ---- */

struct term_probe {
    uint64_t graph;
    const struct base_src *enc;
};

/* Whether KS_ID2TERM of id holds the probe's encoding. */
static cn_status term_same(struct txn *txn, const void *ctx, uint64_t id, const struct base_src *, bool *same)
{
    const struct term_probe *probe = ctx;
    struct store_key key;
    store_key_ids(&key, FMT_KS_ID2TERM, (const uint64_t[]){probe->graph, id}, 2);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    CN_TRY(store_point_read(txn, FMT_KS_ID2TERM, probe->graph, 0, store_key_slice(&key), val, &len, &lob, &found));
    // A term id in KS_TERM2ID always has its committed KS_ID2TERM entry.
    if (!found) return CN_ERR_CORRUPT_PAGE;
    struct store_vsrc stored;
    CN_TRY(store_vsrc_open(txn_env(txn), val, len, lob, true, 0, &stored));
    return store_src_same(&stored.src, probe->enc, same);
}

/* A cut KS_FT_TERM entry keeps its full term after the id. */
static cn_status ft_same(struct txn *, const void *ctx, uint64_t, const struct base_src *tail, bool *same)
{
    return store_src_same(tail, ((const struct term_probe *)ctx)->enc, same);
}

static void scan_end(struct store_scan *scan, uint8_t hash[FMT_KEY_HASH_BYTES])
{
    fmt_key_hash(scan->hash_key, &scan->hash, (cn_slice){nullptr, 0}, true, hash);
}

cn_status store_term_lookup(struct txn *txn, const struct store_dict *dict, const struct store_scan *scan,
                            const uint8_t hash[FMT_KEY_HASH_BYTES], const struct base_src *enc, bool build_only,
                            struct store_key *key, uint32_t *disamb, bool *found, uint64_t *id)
{
    *found = false;
    const bool is_ft = dict->keyspace == FMT_KS_FT_TERM;
    store_key_tag(key, dict->keyspace);
    store_key_u64(key, dict->graph);
    if (is_ft) {
        store_key_u64(key, dict->index);
    } else {
        uint8_t tag = 0;
        CN_TRY(store_src_read(enc, 0, &tag, 1));
        store_key_u8(key, tag);
    }
    const struct term_probe probe = {dict->graph, enc};
    return store_dict_found(txn, dict->keyspace, dict->graph, dict->index, scan, hash, build_only, key, disamb, found,
                            id, is_ft ? ft_same : term_same, &probe);
}

cn_status store_term_key(struct txn *txn, const struct store_dict *dict, const val_ref *term, bool build_only,
                         struct store_key *key, uint32_t *disamb, bool *found, uint64_t *id, struct store_term *probe)
{
    *found = false;
    const bool is_ft = dict->keyspace == FMT_KS_FT_TERM;
    if (!is_ft && term_inline(term, id)) {
        *found = true;
        return CN_OK;
    }
    const struct txn_env *env = txn_env(txn);
    struct store_term own;
    struct store_term *target = probe != nullptr ? probe : &own;
    CN_TRY(store_enc_open(env, term, &target->enc));
    target->scan = (struct store_scan){.hash_key = ((const struct store *)env->store)->hash_key};
    struct scan_sink sink = {{scan_write}, &target->scan};
    CN_TRY(val_key(term, is_ft ? VAL_CMP_CYPHER : VAL_CMP_SPARQL_TERM, env->pool, &sink.sink));
    scan_end(&target->scan, target->hash);
    return store_term_lookup(txn, dict, &target->scan, target->hash, &target->enc.src, build_only, key, disamb, found,
                             id);
}

cn_status store_term_find(struct txn *txn, uint64_t graph, const val_ref *term, bool *found, uint64_t *id)
{
    const struct store_dict dict = {graph, 0, FMT_KS_TERM2ID};
    struct store_key key;
    uint32_t disamb = 0;
    return store_term_key(txn, &dict, term, false, &key, &disamb, found, id, nullptr);
}

cn_status store_ft_term_find(struct txn *txn, uint64_t graph, uint64_t index, const val_ref *term, bool *found,
                             uint64_t *id)
{
    if (store_value_tag(term) != FMT_TAG_STRING) return CN_ERR_TYPE;
    const struct store_dict dict = {graph, index, FMT_KS_FT_TERM};
    struct store_key key;
    uint32_t disamb = 0;
    return store_term_key(txn, &dict, term, false, &key, &disamb, found, id, nullptr);
}

/* A KS_ID2TERM value: inline bytes, or a large value's locator. */
static cn_status id2term_read(struct txn *txn, uint64_t graph, uint64_t id, uint8_t val[STORE_DVAL_MAX], uint32_t *len,
                              bool *lob, lob_loc *loc, bool *found)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_ID2TERM, (const uint64_t[]){graph, id}, 2);
    CN_TRY(store_point_read(txn, FMT_KS_ID2TERM, graph, 0, store_key_slice(&key), val, len, lob, found));
    if (!*found || !*lob) return CN_OK;
    const struct txn_env *env = txn_env(txn);
    *loc = (lob_loc){0};
    base_cursor cur = {val, val + *len};
    if (!fmt_lob_decode(&cur, &loc->lob) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    *loc = lob_loc_of(env->pool, env->sm, &loc->lob);
    return CN_OK;
}

cn_status store_term_get(struct txn *txn, uint64_t graph, uint64_t id, struct val_sink *out)
{
    val_ref term;
    if ((id & INLINE_INT) != 0) {
        if (!inline_term(id, &term)) return CN_ERR_ENTITY_NOT_FOUND;
        return val_encode(&term, out);
    }
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    lob_loc loc;
    CN_TRY(id2term_read(txn, graph, id, val, &len, &lob, &loc, &found));
    if (!found) return CN_ERR_ENTITY_NOT_FOUND;
    if (!lob) return out->write(out, val, len);
    const uint8_t tag = loc.lob.inner_tag;
    CN_TRY(out->write(out, &tag, 1));
    const struct txn_env *env = txn_env(txn);
    for (uint64_t off = 0; off < loc.lob.len;) {
        uint32_t got = 0;
        CN_TRY(lob_read(env->pool, nullptr, &loc, off, val, sizeof val, &got));
        if (got == 0) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(out->write(out, val, got));
        off += got;
    }
    return CN_OK;
}

cn_status store_term_value(struct txn *txn, uint64_t graph, uint64_t id, uint8_t *buf, val_ref *out)
{
    if ((id & INLINE_INT) != 0) return inline_term(id, out) ? CN_OK : CN_ERR_ENTITY_NOT_FOUND;
    uint32_t len = 0;
    bool lob = false, found = false;
    lob_loc loc;
    CN_TRY(id2term_read(txn, graph, id, buf, &len, &lob, &loc, &found));
    if (!found) return CN_ERR_ENTITY_NOT_FOUND;
    if (lob) {
        *out = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(out->u.raw, &loc, sizeof loc);
        return CN_OK;
    }
    base_cursor cur = {buf, buf + len};
    return val_decode(&cur, out) && cur.p == cur.end ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

cn_status store_key_tuple(const struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, uint32_t n,
                          store_tuple_fn *value_of, void *ctx, struct store_key *key, bool *present, bool *cut)
{
    const struct store *store = txn_env(txn)->store;
    struct store_scan scan = {.hash_key = store->hash_key};
    struct scan_sink sink = {{scan_write}, &scan};
    // Several columns are one component: the Cypher key of the list of their values.
    static const uint8_t list_begin[1] = {FMT_RANK_LIST}, item[1] = {0x01}, list_end[1] = {0x00};
    *present = false;
    if (n > 1) store_scan_emit(&scan, list_begin, 1);
    for (uint32_t i = 0; i < n; i++) {
        val_ref value;
        bool has = false;
        CN_TRY(value_of(ctx, i, &value, &has));
        if (!has) return CN_OK;
        if (n > 1) store_scan_emit(&scan, item, 1);
        CN_TRY(val_key(&value, VAL_CMP_CYPHER, txn_env(txn)->pool, &sink.sink));
    }
    if (n > 1) store_scan_emit(&scan, list_end, 1);
    *present = true;
    store_key_ids(key, tag, (const uint64_t[]){graph, index}, 2);
    *cut = scan.len > FMT_KEY_CUT_PREFIX;
    if (!*cut) {
        store_key_bytes(key, (cn_slice){scan.head, scan.len});
        return CN_OK;
    }
    uint8_t hash[FMT_KEY_HASH_BYTES];
    scan_end(&scan, hash);
    uint32_t len = 0;
    CN_TRY(fmt_key_cut((cn_slice){scan.head, FMT_KEY_CUT_PREFIX}, hash, false, 0, key->b + key->len,
                       sizeof key->b - key->len, &len));
    key->len = (uint16_t)(key->len + len);
    return CN_OK;
}

// cppcheck-suppress constParameterCallback ; the store_tuple_fn signature
static cn_status array_value(void *ctx, uint32_t idx, val_ref *out, bool *present)
{
    *out = ((const val_ref *)ctx)[idx];
    *present = true;
    return CN_OK;
}

cn_status store_index_range(const struct txn *txn, uint64_t graph, uint64_t index, const val_ref *values, uint32_t n,
                            uint8_t *low, uint32_t *low_len, uint8_t *high, uint32_t *high_len)
{
    if (n == 0 || n > CAT_PROPS_MAX) return CN_ERR_ARGUMENT;
    struct store_key key;
    bool present = false, cut = false;
    CN_TRY(store_key_tuple(txn, FMT_KS_KEY, graph, index, n, array_value, (void *)values, &key, &present, &cut));
    // Every entry of the value extends the component with its owner, so the range ends at the prefix's successor.
    memcpy(low, key.b, key.len);
    memcpy(high, key.b, key.len);
    *low_len = *high_len = key.len;
    uint32_t last = key.len;
    while (last > 0 && high[last - 1] == 0xFF) last--;
    CN_ASSERT(last > 0);
    high[last - 1]++;
    *high_len = last;
    return CN_OK;
}
