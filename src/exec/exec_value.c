#include "exec_internal.h"

/* Values that the evaluator reads and builds: element properties, map lookups, lists, maps, membership, indexes and
 * slices. Results borrow the bytes of the running evaluation or are counted temp large values. */

static cn_status null_out(val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_NULL};
    return CN_OK;
}

static cn_status type_error(struct exec_ctx *ctx, uint32_t detail)
{
    return exec_error(ctx, CN_ERR_TYPE, detail, nullptr, 0);
}

cn_status exec_value_keep(struct exec_ctx *ctx, val_ref *value)
{
    if (exec_tag_body(value->tag) != EXEC_BODY_BYTES || value->u.s.len == 0) return CN_OK;
    uint8_t *bytes = nullptr;
    CN_TRY(exec_func_bytes(ctx, (uint32_t)value->u.s.len, &bytes));
    memcpy(bytes, value->u.s.ptr, value->u.s.len);
    value->u.s.ptr = bytes;
    return CN_OK;
}

struct text_sink {
    struct val_sink base;
    struct fn_out *out;
};

static cn_status text_sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return fn_out_add(((struct text_sink *)sink)->out, bytes, n);
}

static bool is_number(const val_ref *value)
{
    return value->tag == FMT_TAG_INTEGER || value->tag == FMT_TAG_FLOAT;
}

cn_status fn_out_list(struct fn_out *out, const val_ref *value)
{
    uint8_t head[20];
    base_cursor cur;
    const lob_loc *loc = value->tag == FMT_TAG_LOB_REF ? (const lob_loc *)(const void *)value->u.raw : nullptr;
    if (loc) {
        uint32_t got;
        CN_TRY(lob_read(out->ctx->run.pool, nullptr, loc, 0, head, sizeof head, &got));
        cur = (base_cursor){head, head + got};
    } else
        cur = (base_cursor){value->u.s.ptr, value->u.s.ptr + value->u.s.len};
    uint64_t count, bytes;
    if (!base_rd_leb128(&cur, &count) || !base_rd_leb128(&cur, &bytes)) return CN_ERR_INTERNAL;
    out->count += count;
    CN_TRY(fn_out_add(out, cur.p, base_cursor_remaining(&cur)));
    if (loc) {
        uint8_t chunk[2048];
        for (uint64_t at = sizeof head; at < loc->lob.len;) {
            uint32_t got;
            CN_TRY(lob_read(out->ctx->run.pool, nullptr, loc, at, chunk, sizeof chunk, &got));
            at += got;
            CN_TRY(fn_out_add(out, chunk, got));
        }
    }
    return CN_OK;
}

/* Cypher's + on two values that are not both numbers. With a list on either side, the items of the other list or the
 * other value are joined in order. Two strings are joined, and a string and a number are joined with the number as its
 * text. Anything else is a temporal sum. */
cn_status exec_value_add(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out)
{
    const val_ref *sides[] = {left, right};
    bool lists = fn_tag(left) == FMT_TAG_LIST || fn_tag(right) == FMT_TAG_LIST;
    bool strings = (fn_tag(left) == FMT_TAG_STRING && (fn_tag(right) == FMT_TAG_STRING || is_number(right))) ||
                   (fn_tag(right) == FMT_TAG_STRING && is_number(left));
    if (!lists && !strings) return fn_temporal_add(ctx, left, right, out);
    struct fn_out result;
    cn_status status = CN_OK;
    fn_out_init(&result, ctx, lists ? FMT_TAG_LIST : FMT_TAG_STRING);
    for (uint32_t side = 0; side < 2 && status == CN_OK; side++) {
        if (!lists && is_number(sides[side])) {
            struct text_sink sink = {{text_sink_write}, &result};
            status = val_text(sides[side], VAL_TEXT_PLAIN, &sink.base);
        } else if (!lists) {
            struct fn_text text;
            status = fn_text_open(&text, ctx, sides[side]);
            if (status == CN_OK) status = fn_text_copy(&result, &text, 0, text.len);
        } else if (fn_tag(sides[side]) != FMT_TAG_LIST) {
            status = fn_out_item(&result, sides[side]);
        } else {
            status = fn_out_list(&result, sides[side]);
        }
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

cn_status exec_name_value(struct exec_ctx *ctx, plan_ref ref, val_ref *out)
{
    struct plan_name name;
    CN_TRY(exec_object_get(ctx, ref, &name, sizeof name));
    if (name.is_lob) {
        *out = (val_ref){.tag = FMT_TAG_LOB_REF};
        return exec_object_get(ctx, name.bytes, out->u.raw, sizeof(lob_loc));
    }
    if (name.len > FMT_INLINE_VALUE_MAX) return CN_ERR_INTERNAL;
    uint8_t *bytes = nullptr;
    CN_TRY(exec_func_bytes(ctx, (uint32_t)name.len, &bytes));
    if (name.len > 0) CN_TRY(exec_object_get(ctx, name.bytes, bytes, (uint32_t)name.len));
    *out = (val_ref){.tag = FMT_TAG_STRING, .u.s = {bytes, name.len}};
    return CN_OK;
}

/* Element properties */

struct prop_find {
    struct exec_ctx *ctx;
    uint64_t key;
    val_ref *out;
};

static cn_status prop_take(void *arg, uint64_t prop, cn_slice value_enc, bool is_lob)
{
    struct prop_find *find = arg;
    if (prop != find->key) return CN_OK;
    CN_TRY(store_row_value(find->ctx->txn, value_enc, is_lob, find->out));
    return exec_value_keep(find->ctx, find->out);
}

struct store_owner exec_owner_of(const val_ref *element)
{
    const uint8_t *raw = element->u.raw;
    struct store_owner owner = {.kind = element->tag, .graph = exec_u64_at(raw, 0), .node = exec_u64_at(raw, 1)};
    if (element->tag == FMT_TAG_RELATIONSHIP) {
        owner.type = exec_u64_at(raw, 2);
        owner.dst = exec_u64_at(raw, 3);
        owner.rel_id = exec_u64_at(raw, 4);
    }
    return owner;
}

cn_status exec_value_prop(struct exec_ctx *ctx, const val_ref *element, uint64_t key, val_ref *out)
{
    const struct store_owner owner = exec_owner_of(element);
    *out = (val_ref){.tag = FMT_TAG_NULL};
    struct prop_find find = {ctx, key, out};
    struct exec_prop_slot *slot = element->tag == FMT_TAG_NODE ? exec_stmt_prop_slot(ctx, owner.node, key) : nullptr;
    if (slot != nullptr && slot->len && slot->graph == owner.graph && slot->node == owner.node && slot->key == key)
        return prop_take(&find, key, (cn_slice){slot->bytes, slot->len}, false);
    uint8_t value[FMT_INLINE_VALUE_MAX + 1];
    uint32_t len = 0;
    bool is_lob = false, found = false;
    cn_status status = store_element_prop(ctx->txn, &owner, key, value, &len, &is_lob, &found);
    if (status == CN_ERR_ENTITY_NOT_FOUND)
        return exec_error(ctx, CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY, nullptr, 0);
    CN_TRY(status);
    if (!found) return CN_OK;
    if (slot != nullptr && !is_lob && len <= sizeof slot->bytes) {
        slot->graph = owner.graph;
        slot->node = owner.node;
        slot->key = key;
        slot->len = (uint8_t)len;
        memcpy(slot->bytes, value, len);
    }
    return prop_take(&find, key, (cn_slice){value, len}, is_lob);
}

/* The property that a string names, or null when the database holds no such name. */
static cn_status prop_by_name(struct exec_ctx *ctx, const val_ref *element, const val_ref *key, val_ref *out)
{
    struct val_reader reader;
    struct base_src src;
    bool found = false;
    uint64_t id = 0;
    CN_TRY(val_src_open(&src, &reader, key, &ctx->run));
    CN_TRY(store_name_find(ctx->txn, FMT_NAME_PROPERTY, &src, &found, &id));
    return found ? exec_value_prop(ctx, element, id, out) : null_out(out);
}

/* Maps */

cn_status exec_value_get(struct exec_ctx *ctx, const val_ref *map, const val_ref *key, val_ref *out)
{
    struct fn_iter iter;
    val_ref name, value;
    int8_t tri = 0;
    cn_status status = fn_iter_open(&iter, ctx, map);
    if (status != CN_OK) return status == CN_ERR_TYPE ? type_error(ctx, EXEC_DETAIL_OPERAND_TYPE) : status;
    while ((status = fn_iter_next(&iter, &name, &value)) == CN_OK) {
        status =
            val_equal(&name, key, iter.tag == FMT_TAG_VALUE_MAP ? VAL_CMP_GREMLIN : VAL_CMP_CYPHER, ctx->vals, &tri);
        if (status != CN_OK || tri == 1) break;
    }
    if (status == CN_OK) status = exec_value_keep(ctx, &value);
    if (status == CN_OK) *out = value;
    fn_iter_close(&iter);
    return status == CN_EOF ? null_out(out) : status;
}

cn_status fn_out_map_key(struct fn_out *map, struct exec_ctx *ctx, const val_ref *key)
{
    if (map->tag == FMT_TAG_VALUE_MAP) return fn_out_item(map, key);
    if (key->tag == FMT_TAG_STRING) return fn_out_key(map, key->u.s.ptr, key->u.s.len);
    struct val_reader reader;
    uint8_t window[512];
    base_wcursor cur = {window, window + 10};
    uint32_t got = 0;
    cn_status status = val_reader_open(&reader, key, &ctx->run);
    if (status == CN_OK && !base_wr_leb128(&cur, reader.len)) status = CN_ERR_INTERNAL;
    if (status == CN_OK) status = fn_out_add(map, window, (uint64_t)(cur.p - window));
    while (status == CN_OK && (status = val_reader_read(&reader, window, sizeof window, &got)) == CN_OK)
        status = fn_out_add(map, window, got);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status key_order(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, int8_t *ord)
{
    uint8_t rel = 0;
    bool strings = fn_tag(left) == FMT_TAG_STRING && fn_tag(right) == FMT_TAG_STRING;
    return val_compare(left, right, strings ? VAL_CMP_CYPHER : VAL_CMP_GREMLIN, ctx->vals, ord, &rel);
}

cn_status exec_value_map(struct exec_ctx *ctx, val_ref *pairs, uint32_t n, val_ref *out)
{
    // Insertion sort keeps equal keys in order, so the last of them is the one written.
    int8_t ord = 0;
    for (size_t i = 1; i < n; i++)
        for (size_t at = 2 * i; at > 0; at -= 2) {
            CN_TRY(key_order(ctx, &pairs[at - 2], &pairs[at], &ord));
            if (ord <= 0) break;
            const val_ref swap[2] = {pairs[at], pairs[at + 1]};
            pairs[at] = pairs[at - 2];
            pairs[at + 1] = pairs[at - 1];
            pairs[at - 2] = swap[0];
            pairs[at - 1] = swap[1];
        }
    struct fn_out map;
    uint8_t tag = FMT_TAG_MAP;
    for (size_t i = 0; i < n; i++)
        if (fn_tag(&pairs[2 * i]) != FMT_TAG_STRING) tag = FMT_TAG_VALUE_MAP;
    fn_out_init(&map, ctx, tag);
    cn_status status = CN_OK;
    for (size_t at = 0; at < 2 * (size_t)n && status == CN_OK; at += 2) {
        if (at + 2 < 2 * (size_t)n) {
            status = key_order(ctx, &pairs[at], &pairs[at + 2], &ord);
            if (status != CN_OK || ord == 0) continue;
        }
        status = fn_out_map_key(&map, ctx, &pairs[at]);
        if (status == CN_OK) status = fn_out_item(&map, &pairs[at + 1]);
    }
    if (status == CN_OK) return fn_out_end(&map, out);
    fn_out_close(&map);
    return status;
}

/* Both maps give their keys in order, so one pass merges them. */
cn_status exec_value_map_join(struct exec_ctx *ctx, const val_ref *lower, const val_ref *upper, val_ref *out)
{
    struct fn_iter iters[2];
    struct fn_out map;
    val_ref keys[2], values[2];
    cn_status ends[2] = {CN_EOF, CN_EOF};
    CN_TRY(fn_iter_open(&iters[0], ctx, lower));
    cn_status status = fn_iter_open(&iters[1], ctx, upper);
    if (status != CN_OK) {
        fn_iter_close(&iters[0]);
        return status;
    }
    bool typed = fn_tag(lower) == FMT_TAG_VALUE_MAP || fn_tag(upper) == FMT_TAG_VALUE_MAP;
    fn_out_init(&map, ctx, typed ? FMT_TAG_VALUE_MAP : FMT_TAG_MAP);
    for (int side = 0; side < 2 && status == CN_OK; side++) {
        ends[side] = fn_iter_next(&iters[side], &keys[side], &values[side]);
        if (ends[side] != CN_EOF) status = ends[side];
    }
    while (status == CN_OK && (ends[0] == CN_OK || ends[1] == CN_OK)) {
        int8_t ord = ends[0] != CN_OK ? 1 : -1;
        if (ends[0] == CN_OK && ends[1] == CN_OK) status = key_order(ctx, &keys[0], &keys[1], &ord);
        const int side = ord >= 0;
        if (status == CN_OK) status = fn_out_map_key(&map, ctx, &keys[side]);
        if (status == CN_OK) status = fn_out_item(&map, &values[side]);
        // An equal key is taken from both sides; the entry written was that of upper.
        for (int step = 0; step < 2 && status == CN_OK; step++) {
            if (step != side && ord != 0) continue;
            ends[step] = fn_iter_next(&iters[step], &keys[step], &values[step]);
            if (ends[step] != CN_EOF) status = ends[step];
        }
    }
    fn_iter_close(&iters[0]);
    fn_iter_close(&iters[1]);
    if (status == CN_OK) return fn_out_end(&map, out);
    fn_out_close(&map);
    return status;
}

/* Lists */

cn_status exec_value_list(struct exec_ctx *ctx, const val_ref *items, uint32_t n, uint64_t wraps, val_ref *out)
{
    struct fn_out list;
    fn_out_init(&list, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    if (wraps > 0)
        status = fn_out_nested(&list, items, n, wraps - 1);
    else
        for (uint32_t i = 0; i < n && status == CN_OK; i++) status = fn_out_item(&list, &items[i]);
    if (status == CN_OK) return fn_out_end(&list, out);
    fn_out_close(&list);
    return status;
}

/* Opens a list operand; CN_EOF for null, for which the result is null. */
static cn_status list_open(struct fn_iter *iter, struct exec_ctx *ctx, const val_ref *list)
{
    if (fn_is_null(list)) return CN_EOF;
    if (fn_tag(list) != FMT_TAG_LIST) return type_error(ctx, EXEC_DETAIL_OPERAND_TYPE);
    return fn_iter_open(iter, ctx, list);
}

struct in_key {
    struct val_sink sink;
    struct in_slot slot;
    uint64_t hash;
    struct pc_array *array;
    uint64_t at;
    bool insert, different;
};

static cn_status in_bytes(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct in_key *key = (struct in_key *)sink;
    if (!key->array) {
        uint64_t used = key->slot.len;
        for (uint32_t i = 0; i < n; i++) {
            if (used + i < sizeof key->slot.bytes) key->slot.bytes[used + i] = bytes[i];
            key->hash = (key->hash ^ bytes[i]) * 1099511628211ull;
        }
        key->slot.len += n;
        return CN_OK;
    }
    while (n) {
        uint8_t *buf = (uint8_t *)&key->slot;
        uint32_t pos = (uint32_t)(key->at % sizeof key->slot);
        uint32_t take = sizeof key->slot - pos;
        if (take > n) take = n;
        uint64_t index = key->at / sizeof key->slot;
        if (key->insert) {
            memcpy(buf + pos, bytes, take);
            if (pos + take == sizeof key->slot) CN_TRY(pc_array_set(key->array, index, buf));
        } else {
            if (!pos) CN_TRY(pc_array_get(key->array, index, buf));
            if (memcmp(buf + pos, bytes, take)) key->different = true;
        }
        bytes += take;
        n -= take;
        key->at += take;
    }
    return CN_OK;
}

static cn_status in_encode(struct exec_ctx *ctx, uint8_t mode, const val_ref *value, struct in_key *key)
{
    // Gremlin orders equal numbers by type, but within() compares them by value.
    uint8_t tag = fn_tag(value);
    if (mode == VAL_CMP_GREMLIN && (tag == FMT_TAG_INTEGER || tag == FMT_TAG_FLOAT || tag == FMT_TAG_DECIMAL)) {
        CN_TRY(in_bytes(&key->sink, (const uint8_t[]){0}, 1));
        mode = VAL_CMP_CYPHER;
    }
    return val_key(value, mode, ctx->run.pool, &key->sink);
}

void exec_long_key_reset(struct exec_long_key *key)
{
    if (key->tail_open) tmp_stream_drop(&key->tail);
    key->tail_open = 0;
    key->len = 0;
}

cn_status exec_long_key_store(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct exec_long_key *key = ((struct exec_key_sink *)sink)->key;
    if (key->len < EXEC_KEY_WINDOW) {
        uint32_t room = EXEC_KEY_WINDOW - (uint32_t)key->len;
        uint32_t part = n < room ? n : room;
        memcpy(key->window + key->len, bytes, part);
        key->len += part;
        bytes += part;
        n -= part;
    }
    if (n == 0) return CN_OK;
    if (!key->tail_open) {
        CN_TRY(tmp_stream_create(key->run, TMP_REWINDABLE, &key->tail));
        key->tail_open = 1;
    }
    CN_TRY(tmp_stream_append(&key->tail, (cn_slice){bytes, n}));
    key->len += n;
    return CN_OK;
}

cn_status exec_long_key_seal(struct exec_long_key *key)
{
    return key->tail_open ? tmp_stream_seal(&key->tail) : CN_OK;
}

cn_status exec_long_key_compare(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct exec_key_sink *cmp = (struct exec_key_sink *)sink;
    const struct exec_long_key *key = cmp->key;
    while (n > 0 && cmp->sign == 0) {
        if (cmp->pos >= key->len) {
            cmp->sign = 1;
            break;
        }
        uint8_t chunk[512];
        const uint8_t *ref = chunk;
        uint64_t avail = key->len - cmp->pos;
        uint32_t part = avail < n ? (uint32_t)avail : n;
        if (cmp->pos < EXEC_KEY_WINDOW) {
            uint32_t room = EXEC_KEY_WINDOW - (uint32_t)cmp->pos;
            part = part < room ? part : room;
            ref = key->window + cmp->pos;
        } else {
            uint32_t got = 0;
            part = part < sizeof chunk ? part : (uint32_t)sizeof chunk;
            CN_TRY(tmp_stream_read_at(&cmp->key->tail, cmp->pos - EXEC_KEY_WINDOW, chunk, part, &got));
            if (got != part) return CN_ERR_INTERNAL;
        }
        int diff = memcmp(bytes, ref, part);
        if (diff != 0) cmp->sign = diff < 0 ? -1 : 1;
        cmp->pos += part;
        bytes += part;
        n -= part;
    }
    return CN_OK;
}

int exec_long_key_sign(const struct exec_key_sink *cmp)
{
    if (cmp->sign != 0) return cmp->sign;
    return cmp->pos < cmp->key->len ? -1 : 0;
}

cn_status exec_in_probe(struct exec_ctx *ctx, struct pc_array *array, uint64_t base, uint64_t count, uint8_t mode,
                        const val_ref *value, bool insert, bool *found)
{
    struct in_key key = {.sink = {in_bytes}};
    CN_TRY(in_encode(ctx, mode, value, &key));
    uint64_t slots = 2 * count + 1;
    uint64_t pos = exec_hg_hash((const uint8_t *)&key.hash, sizeof key.hash) % slots;
    for (;;) {
        struct in_slot slot;
        CN_TRY(pc_array_get(array, base + pos, &slot));
        *found = slot.len != 0;
        if (!*found && !insert) return CN_OK;
        if (!*found || (slot.len == key.slot.len && !memcmp(slot.bytes, key.slot.bytes, sizeof slot.bytes))) {
            if (key.slot.len > sizeof slot.bytes) {
                uint64_t tail = *found ? slot.tail : pc_array_size(array);
                if (tail < base + slots) tail = base + slots;
                struct in_key full = {.sink = {in_bytes}, .array = array, .at = tail * sizeof slot, .insert = !*found};
                CN_TRY(in_encode(ctx, mode, value, &full));
                if (full.insert && full.at % sizeof slot)
                    CN_TRY(pc_array_set(array, full.at / sizeof slot, &full.slot));
                key.slot.tail = tail;
                if (full.different) {
                    pos = (pos + 1) % slots;
                    continue;
                }
            }
            return *found ? CN_OK : pc_array_set(array, base + pos, &key.slot);
        }
        pos = (pos + 1) % slots;
    }
}

cn_status exec_value_in(struct exec_ctx *ctx, uint8_t mode, const val_ref *item, const val_ref *list, val_ref *out)
{
    struct fn_iter iter;
    cn_status status = list_open(&iter, ctx, list);
    if (status == CN_EOF) return null_out(out);
    CN_TRY(status);
    val_ref key, value;
    int8_t tri = 0, acc = 0;
    while (acc != 1 && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        status = val_equal(item, &value, mode, ctx->vals, &tri);
        if (status != CN_OK) break;
        acc = (int8_t)(tri == 1 ? 1 : tri < 0 ? -1 : acc);
    }
    fn_iter_close(&iter);
    if (status != CN_OK && status != CN_EOF) return status;
    *out = (val_ref){.tag = acc < 0 ? FMT_TAG_NULL : acc ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    return CN_OK;
}

/* A list position; a negative index counts from the end. false when it falls outside [0, count]. */
static bool position(int64_t index, uint64_t count, uint64_t *pos)
{
    if (index >= 0) {
        *pos = (uint64_t)index;
        return *pos <= count;
    }
    uint64_t back = index == INT64_MIN ? (uint64_t)INT64_MAX + 1 : (uint64_t)-index;
    if (back > count) return false;
    *pos = count - back;
    return true;
}

/* The head of a large list does not reach fn_iter, so the list is counted by a second read, and only for a negative
 * position. */
static cn_status items_count(struct exec_ctx *ctx, const struct fn_iter *iter, const val_ref *list, uint64_t *count)
{
    *count = iter->count;
    if (iter->items == nullptr) return CN_OK;
    struct fn_iter again;
    CN_TRY(fn_iter_open(&again, ctx, list));
    val_ref key, value;
    cn_status status = CN_OK;
    for (*count = 0; (status = fn_iter_next(&again, &key, &value)) == CN_OK;) (*count)++;
    fn_iter_close(&again);
    return status == CN_EOF ? CN_OK : status;
}

cn_status exec_value_index(struct exec_ctx *ctx, const val_ref *subject, const val_ref *index, val_ref *out)
{
    if (fn_tag(subject) == FMT_TAG_VALUE_MAP) return exec_value_get(ctx, subject, index, out);
    if (fn_is_null(subject) || fn_is_null(index)) return null_out(out);
    uint8_t tag = fn_tag(subject);
    if (tag == FMT_TAG_MAP || tag == FMT_TAG_NODE || tag == FMT_TAG_RELATIONSHIP) {
        if (fn_tag(index) != FMT_TAG_STRING) return type_error(ctx, EXEC_DETAIL_MAP_KEY_NOT_STRING);
        return tag == FMT_TAG_MAP ? exec_value_get(ctx, subject, index, out) : prop_by_name(ctx, subject, index, out);
    }
    if (tag != FMT_TAG_LIST) return type_error(ctx, EXEC_DETAIL_OPERAND_TYPE);
    if (index->tag != FMT_TAG_INTEGER) return type_error(ctx, EXEC_DETAIL_INDEX_NOT_INTEGER);
    struct fn_iter iter;
    CN_TRY(fn_iter_open(&iter, ctx, subject));
    uint64_t pos = 0, count = UINT64_MAX;
    val_ref key, value;
    cn_status status = index->u.i < 0 ? items_count(ctx, &iter, subject, &count) : CN_OK;
    if (status == CN_OK) status = position(index->u.i, count, &pos) && pos < count ? CN_OK : CN_EOF;
    for (uint64_t i = 0; status == CN_OK && i <= pos; i++) status = fn_iter_next(&iter, &key, &value);
    if (status == CN_OK) status = exec_value_keep(ctx, &value);
    if (status == CN_OK) *out = value;
    fn_iter_close(&iter);
    return status == CN_EOF ? null_out(out) : status;
}

cn_status exec_value_slice(struct exec_ctx *ctx, const val_ref *list, const val_ref *from, const val_ref *upto,
                           val_ref *out)
{
    if (fn_is_null(list) || (from != nullptr && fn_is_null(from)) || (upto != nullptr && fn_is_null(upto)))
        return null_out(out);
    if (fn_tag(list) != FMT_TAG_LIST) return type_error(ctx, EXEC_DETAIL_OPERAND_TYPE);
    if ((from != nullptr && from->tag != FMT_TAG_INTEGER) || (upto != nullptr && upto->tag != FMT_TAG_INTEGER))
        return type_error(ctx, EXEC_DETAIL_INDEX_NOT_INTEGER);
    struct fn_iter iter;
    CN_TRY(fn_iter_open(&iter, ctx, list));
    uint64_t count = UINT64_MAX;
    bool back = (from != nullptr && from->u.i < 0) || (upto != nullptr && upto->u.i < 0);
    cn_status status = back ? items_count(ctx, &iter, list, &count) : CN_OK;
    uint64_t low = 0, high = count;
    if (from != nullptr && !position(from->u.i, count, &low)) low = from->u.i < 0 ? 0 : count;
    if (upto != nullptr && !position(upto->u.i, count, &high)) high = upto->u.i < 0 ? 0 : count;
    struct fn_out items;
    fn_out_init(&items, ctx, FMT_TAG_LIST);
    val_ref key, value;
    for (uint64_t i = 0; status == CN_OK && i < high; i++) {
        status = fn_iter_next(&iter, &key, &value);
        if (status == CN_OK && i >= low) status = fn_out_item(&items, &value);
    }
    if (status == CN_EOF) status = CN_OK;
    fn_iter_close(&iter);
    if (status == CN_OK) return fn_out_end(&items, out);
    fn_out_close(&items);
    return status;
}

void exec_held_close(struct exec_ctx *ctx, struct exec_held *held)
{
    if (!held->open) return;
    if (held->value.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)held->value.u.raw);
    val_builder_close(&held->builder);
    *held = (struct exec_held){0};
}

cn_status exec_held_begin(struct exec_ctx *ctx, struct exec_held *held, uint8_t tag)
{
    exec_held_close(ctx, held);
    held->open = true;
    held->value = (val_ref){.tag = FMT_TAG_NULL};
    return val_builder_init(&held->builder, &ctx->run, tag);
}

cn_status exec_held_end(struct exec_ctx *ctx, struct exec_held *held)
{
    CN_TRY(val_builder_finish(&held->builder, &held->value));
    if (held->value.tag != FMT_TAG_LOB_REF) {
        val_builder_keep(&held->builder, &held->value, held->bytes);
        return CN_OK;
    }
    const cn_status status = exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)held->value.u.raw);
    if (status != CN_OK) lob_drop_temp(&ctx->run, (const lob_loc *)(const void *)held->value.u.raw);
    if (status != CN_OK) held->value = (val_ref){.tag = FMT_TAG_NULL};
    return status;
}
