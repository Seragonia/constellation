/* Values across interfaces: the value encoding of a val_ref, builders that collect a value in a pinned temp page or a
 * temp large value, and readers that stream a value's content, large ones through lob_read. */
#include "val_internal.h"

#include "tmp.h"

enum : uint32_t {
    /* Tag, count and byte length LEB128 fit before the body, so the finished encoding is contiguous. */
    HEAD_ROOM = 1 + 10 + 10,
    BODY_AT = FMT_PAGE_HDR_BYTES + HEAD_ROOM,
};

/* Everything but the check: false for an unknown tag or a fixed body the head refuses. */
static bool encode_into(const val_ref *value, base_wcursor *cur)
{
    uint8_t scalar[8];
    struct fmt_value_head head = {.tag = value->tag};
    switch (value->tag) {
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
    case FMT_TAG_IRI:
        head.count = value->u.s.len;
        return fmt_value_head_encode(&head, cur) && base_wr_bytes(cur, value->u.s.ptr, value->u.s.len);
    case FMT_TAG_VALUE_MAP:
    case FMT_TAG_OBJECT_PATH:
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_MAP:
    case FMT_TAG_PATH:
    case FMT_TAG_DECIMAL:
    case FMT_TAG_VECTOR:
    case FMT_TAG_RDF_LITERAL:
    case FMT_TAG_PROPERTY: return base_wr_u8(cur, value->tag) && base_wr_bytes(cur, value->u.s.ptr, value->u.s.len);
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT:
        memcpy(scalar, &value->u.i, sizeof scalar);
        head.fixed = (cn_slice){scalar, sizeof scalar};
        break;
    default: head.fixed = (cn_slice){value->u.raw, fmt_value_head_layout(value->tag) & FMT_HEAD_FIXED_MASK}; break;
    }
    return fmt_value_head_encode(&head, cur);
}

static bool content_tag(uint8_t tag)
{
    return tag == FMT_TAG_STRING || tag == FMT_TAG_BYTES || tag == FMT_TAG_IRI;
}

static bool body_tag(uint8_t tag)
{
    return val_is_container(tag) ||
           tag == FMT_TAG_DECIMAL || tag == FMT_TAG_VECTOR || tag == FMT_TAG_RDF_LITERAL || tag == FMT_TAG_PROPERTY;
}

/* The encoding is checked with val_decode before the sink sees a byte, so it never writes what the decoder refuses. */
cn_status val_encode(const val_ref *value, struct val_sink *sink)
{
    uint8_t bytes[FMT_INLINE_VALUE_MAX + HEAD_ROOM];
    if (value->tag == FMT_TAG_LOB_REF) return CN_ERR_UNSUPPORTED;
    bool sliced = content_tag(value->tag) || body_tag(value->tag);
    if (sliced && value->u.s.len > FMT_INLINE_VALUE_MAX) return CN_ERR_UNSUPPORTED;
    base_wcursor cur = {bytes, bytes + sizeof bytes};
    if (!encode_into(value, &cur)) return CN_ERR_ARGUMENT;
    uint32_t len = (uint32_t)(cur.p - bytes);
    if (len > FMT_INLINE_VALUE_MAX) return CN_ERR_UNSUPPORTED;
    base_cursor check = {bytes, cur.p};
    val_ref back;
    if (!val_decode(&check, &back) || check.p != cur.p) return CN_ERR_ARGUMENT;
    return sink->write(sink, bytes, len);
}

static uint32_t builder_tree(const struct val_builder *builder)
{
    return (uint32_t)builder->id;
}

/* Fixes the builder's page and checks that it is still the builder's, as buf checks only a temp page's CRC and id. */
static cn_status builder_fix(struct val_builder *builder, enum buf_mode mode, buf_frame **out)
{
    struct run_ctx *ctx = builder->ctx;
    cn_status status = buf_fix(ctx->pool, tmp_space_slot(ctx->temp), (fmt_pref){builder->page, 0}, FMT_PAGE_TEMP_DATA,
                               builder_tree(builder), mode, out);
    if (status == CN_ERR_CORRUPT_PAGE || status == CN_ERR_CORRUPT_TRUNCATED) status = CN_ERR_CORRUPT_TEMP;
    if (status != CN_OK) return base_error_set(ctx->error, status, 0, "temp read failed");
    const uint8_t *data = buf_data(*out);
    if (data[4] != FMT_PAGE_TEMP_DATA || val_rd_u32(data + 24) != builder_tree(builder)) {
        buf_unfix(ctx->pool, *out, mode);
        *out = nullptr;
        return base_error_set(ctx->error, CN_ERR_CORRUPT_TEMP, 0, "temp page of another value");
    }
    return CN_OK;
}

static cn_status builder_open(struct val_builder *builder, struct run_ctx *ctx)
{
    builder->id = tmp_space_new_id(ctx->temp);
    CN_TRY(tmp_pages_alloc(ctx, 1, &builder->page));
    buf_frame *frame = nullptr;
    cn_status status =
        buf_new(ctx->pool, tmp_space_slot(ctx->temp), builder->page, FMT_PAGE_TEMP_DATA, builder_tree(builder), &frame);
    if (status != CN_OK) {
        tmp_pages_free(ctx, builder->page, 1);
        builder->page = 0;
        return base_error_set(ctx->error, status, 0, "temp write failed");
    }
    buf_unfix(ctx->pool, frame, BUF_EXCLUSIVE);
    builder->open = true;
    return CN_OK;
}

cn_status val_builder_init(struct val_builder *builder, struct run_ctx *ctx, uint8_t tag)
{
    *builder = (struct val_builder){.ctx = ctx, .tag = tag};
    if (!content_tag(tag) && (!val_is_container(tag) || tag == FMT_TAG_PATH || tag == FMT_TAG_SET)) return CN_ERR_TYPE;
    return builder_open(builder, ctx);
}

cn_status val_builder_init_encoded(struct val_builder *builder, struct run_ctx *ctx, uint8_t tag)
{
    *builder = (struct val_builder){.ctx = ctx, .tag = tag, .encoded = true};
    if ((!content_tag(tag) && !body_tag(tag)) || tag == FMT_TAG_PROPERTY) return CN_ERR_TYPE;
    return builder_open(builder, ctx);
}

/* Moves the inline body into a temp large value, which takes every later append. */
static cn_status builder_spill(struct val_builder *builder)
{
    cn_status status = lob_write_begin(&builder->lob, &(struct lob_target){.ctx = builder->ctx}, builder->tag);
    builder->large = true;
    if (status != CN_OK) return status;
    buf_frame *frame = nullptr;
    CN_TRY(builder_fix(builder, BUF_SHARED, &frame));
    status = lob_write(&builder->lob, (cn_slice){buf_data(frame) + BODY_AT, builder->len});
    buf_unfix(builder->ctx->pool, frame, BUF_SHARED);
    return status;
}

cn_status val_builder_append(struct val_builder *builder, cn_slice bytes)
{
    CN_ASSERT(builder->open && builder->frame == nullptr);
    if (builder->status != CN_OK) return builder->status;
    if (bytes.len == 0) return CN_OK;
    if (!builder->large && bytes.len > FMT_INLINE_VALUE_MAX - builder->len) {
        cn_status status = builder_spill(builder);
        if (status != CN_OK) return builder->status = status;
    }
    if (builder->large) return builder->status = lob_write(&builder->lob, bytes);
    buf_frame *frame = nullptr;
    cn_status status = builder_fix(builder, BUF_EXCLUSIVE, &frame);
    if (status != CN_OK) return builder->status = status;
    memcpy(buf_data(frame) + BODY_AT + builder->len, bytes.ptr, bytes.len);
    buf_mark_dirty(builder->ctx->pool, frame);
    buf_unfix(builder->ctx->pool, frame, BUF_EXCLUSIVE);
    builder->len += (uint32_t)bytes.len;
    return CN_OK;
}

/* The number of whole item encodings in a list body, or of entries in a map body; false when the bytes are not whole
 * items. */
static bool body_items(const uint8_t *body, uint32_t len, bool map, uint64_t *count)
{
    base_cursor cur = {body, body + len};
    val_ref item;
    uint64_t key_len = 0;
    const uint8_t *key = nullptr;
    *count = 0;
    while (cur.p != cur.end) {
        if (map && (!base_rd_leb128(&cur, &key_len) || !base_rd_bytes(&cur, key_len, &key))) return false;
        if (!val_value_read(&cur, true, &item)) return false;
        (*count)++;
    }
    return true;
}

/* Well-formed UTF-8, read in pieces; a character cut by a piece's end is read again from its start. */
static bool utf8_span(const struct val_span *text)
{
    uint8_t piece[256];
    for (uint64_t pos = 0; pos < text->len;) {
        uint32_t n = text->len - pos < sizeof piece ? (uint32_t)(text->len - pos) : (uint32_t)sizeof piece;
        const uint8_t *bytes = val_span_at(text, pos, piece, n);
        if (bytes == nullptr) return false;
        size_t done = base_utf8_check(bytes, n);
        if (done == 0) return false;
        pos += done;
    }
    return true;
}

/* Limbs below 10^9; val_num_from_span checks the rest of the layout. */
static bool limbs_valid(const struct val_span *body)
{
    uint8_t piece[256];
    struct val_num num;
    if (!val_num_from_span(body, &num)) return false;
    struct val_span limbs = {.large = body->large, .off = num.limbs_at, .len = 4 * num.n_limbs};
    for (uint64_t pos = 0; pos < limbs.len; pos += sizeof piece) {
        uint32_t n = limbs.len - pos < sizeof piece ? (uint32_t)(limbs.len - pos) : (uint32_t)sizeof piece;
        const uint8_t *bytes = val_span_at(&limbs, pos, piece, n);
        if (bytes == nullptr) return false;
        for (uint32_t i = 0; i < n; i += 4)
            if (val_rd_u32(bytes + i) >= VAL_LIMB_BASE) return false;
    }
    return true;
}

/* What val_decode checks of an item longer than an inline value, whose layout the walk has checked. */
static bool big_valid(const struct val_item *item)
{
    struct val_literal literal;
    switch (item->v.tag) {
    case FMT_TAG_STRING:
    case FMT_TAG_IRI: return utf8_span(&item->span);
    case FMT_TAG_DECIMAL: return limbs_valid(&item->span);
    case FMT_TAG_RDF_LITERAL:
        return val_literal_of(&item->span, &literal) && utf8_span(&literal.lexical) && utf8_span(&literal.language) &&
               literal.direction <= FMT_DIR_RTL && (literal.direction == FMT_DIR_NONE || literal.language.len != 0);
    default: return true;
    }
}

/* Walks the whole large value as a reader would, checking its long items as val_decode checks short ones. */
[[gnu::noinline]] static cn_status large_walk(struct val_large *large, const val_ref *value, struct pc_stack *spill)
{
    struct val_walk walk;
    struct val_item item;
    val_walk_init(&walk, value, large);
    walk.spill = spill;
    do {
        if (!val_walk_next(&walk, &item)) return val_walk_error(&walk);
        if (item.span.large != nullptr && item.ev != VAL_EV_BEGIN && !big_valid(&item))
            return large->status != CN_OK ? large->status : CN_ERR_ARGUMENT;
    } while (item.ev != VAL_EV_DONE);
    return CN_OK;
}

[[gnu::noinline]] static cn_status property_items(struct val_large *large, const val_ref *value)
{
    struct val_walk walk;
    struct val_item item;
    val_walk_init(&walk, value, large);
    do {
        if (!val_walk_next(&walk, &item)) return val_walk_error(&walk);
        if (item.ev == VAL_EV_BEGIN && (item.v.tag == FMT_TAG_VALUE_MAP || item.v.tag == FMT_TAG_OBJECT_PATH))
            return CN_ERR_TYPE;
    } while (item.ev != VAL_EV_DONE);
    return CN_OK;
}

cn_status val_check_property(struct buf_pool *pool, const val_ref *value)
{
    struct val_large large;
    uint8_t tag = value->tag;
    if (tag == FMT_TAG_LOB_REF) {
        val_large_init(&large, pool, value);
        tag = large.loc.lob.inner_tag;
    }
    if (tag == FMT_TAG_VALUE_MAP || tag == FMT_TAG_OBJECT_PATH) return CN_ERR_TYPE;
    if (tag != FMT_TAG_LIST && tag != FMT_TAG_MAP && tag != FMT_TAG_SET) return CN_OK;
    return property_items(value->tag == FMT_TAG_LOB_REF ? &large : nullptr, value);
}

/* A value nested deeper than the walk keeps frames is checked in one pass, its outer frames in a spill. */
static cn_status large_check(struct run_ctx *ctx, const val_ref *value)
{
    struct val_large large;
    struct pc_stack spill;
    val_large_init(&large, ctx->pool, value);
    cn_status status = pc_stack_open(&spill, ctx, sizeof(struct val_deep));
    if (status != CN_OK) return status;
    status = large_walk(&large, value, &spill);
    pc_stack_close(&spill);
    return status == CN_ERR_CORRUPT_PAGE ? CN_ERR_ARGUMENT : status;
}

[[gnu::noinline]] static cn_status items_count(struct val_large *large, bool map, uint64_t *count)
{
    struct val_walk walk;
    if (val_walk_count(&walk, large, map, large->loc.lob.len, count)) return CN_OK;
    return large->status != CN_OK ? large->status : CN_ERR_ARGUMENT;
}

/* A large value is its encoding after the tag: the head, then the content written so far, copied behind it. A list or
 * map counts its items. */
static cn_status body_copy(struct val_builder *builder, const val_ref *items, lob_loc *out)
{
    struct val_large large;
    uint64_t count = 0;
    val_large_init(&large, builder->ctx->pool, items);
    if (content_tag(builder->tag))
        count = large.loc.lob.len;
    else if (builder->checked)
        count = builder->items;
    else
        CN_TRY(items_count(&large, builder->tag == FMT_TAG_MAP, &count));
    if (builder->tag == FMT_TAG_VALUE_MAP) {
        if (count % 2 != 0) return CN_ERR_ARGUMENT;
        count /= 2;
    }
    struct fmt_value_head head = {.count = count, .byte_len = large.loc.lob.len, .tag = builder->tag};
    uint8_t bytes[HEAD_ROOM];
    base_wcursor cur = {bytes, bytes + sizeof bytes};
    if (!fmt_value_head_encode(&head, &cur)) return CN_ERR_ARGUMENT;
    cn_status status = lob_write_begin(&builder->lob, &(struct lob_target){.ctx = builder->ctx}, builder->tag);
    if (status == CN_OK) status = lob_write(&builder->lob, (cn_slice){bytes + 1, (uint64_t)(cur.p - bytes - 1)});
    // The copy of a value of any size ends when its statement is cancelled, as its appends do.
    const _Atomic uint32_t *cancel = builder->ctx->cancel;
    for (uint64_t off = 0; status == CN_OK && off < large.loc.lob.len;) {
        uint32_t n = 0;
        status = lob_read(builder->ctx->pool, nullptr, &large.loc, off, large.window, VAL_WINDOW, &n);
        if (status == CN_OK) status = lob_write(&builder->lob, (cn_slice){large.window, n});
        if (status == CN_OK && cancel != nullptr && atomic_load(cancel) != 0) status = CN_ERR_CANCELLED;
        off += n;
    }
    return status == CN_OK ? lob_write_end(&builder->lob, out) : status;
}

static cn_status finish_large(struct val_builder *builder, val_ref *out)
{
    struct run_ctx *ctx = builder->ctx;
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    lob_loc *loc = (lob_loc *)(void *)value.u.raw;
    CN_TRY(lob_write_end(&builder->lob, loc));
    cn_status status = CN_OK;
    if (!builder->encoded) {
        lob_loc body = *loc;
        status = body_copy(builder, &value, loc);
        lob_drop_temp(ctx, &body);
        if (status != CN_OK) return status;
    }
    if (!builder->checked) status = large_check(ctx, &value);
    if (status != CN_OK) {
        lob_drop_temp(ctx, loc);
        return status;
    }
    *out = value;
    return CN_OK;
}

/* An encoded value: the tag right before the bytes appended, decoded in place when it fits inline. */
static cn_status finish_encoded(struct val_builder *builder, val_ref *out)
{
    if (1 + builder->len > FMT_INLINE_VALUE_MAX) {
        cn_status status = builder_spill(builder);
        return builder->status = status != CN_OK ? status : finish_large(builder, out);
    }
    buf_frame *frame = nullptr;
    CN_TRY(builder_fix(builder, BUF_EXCLUSIVE, &frame));
    buf_data(frame)[BODY_AT - 1] = builder->tag;
    buf_mark_dirty(builder->ctx->pool, frame);
    buf_unfix(builder->ctx->pool, frame, BUF_EXCLUSIVE);
    CN_TRY(builder_fix(builder, BUF_PIN, &builder->frame));
    const uint8_t *body = buf_data(builder->frame) + BODY_AT;
    base_cursor cur = {body - 1, body + builder->len};
    if (!val_decode(&cur, out) || cur.p != body + builder->len) {
        buf_unfix(builder->ctx->pool, builder->frame, BUF_PIN);
        builder->frame = nullptr;
        return builder->status = CN_ERR_ARGUMENT;
    }
    return CN_OK;
}

cn_status val_builder_finish_items(struct val_builder *builder, uint64_t items, val_ref *out)
{
    CN_ASSERT(builder->tag == FMT_TAG_LIST && !builder->encoded);
    builder->checked = builder->large;
    builder->items = items;
    return val_builder_finish(builder, out);
}

/* The head goes right before the body, so an inline encoding is one run of bytes in the pinned page. */
cn_status val_builder_finish(struct val_builder *builder, val_ref *out)
{
    CN_ASSERT(builder->open && builder->frame == nullptr);
    *out = (val_ref){0};
    if (builder->status != CN_OK) return builder->status;
    if (builder->large) return builder->status = finish_large(builder, out);
    if (builder->encoded) return finish_encoded(builder, out);
    buf_frame *frame = nullptr;
    CN_TRY(builder_fix(builder, BUF_EXCLUSIVE, &frame));
    uint8_t *body = buf_data(frame) + BODY_AT;
    uint32_t len = builder->len;
    struct fmt_value_head head = {.count = len, .byte_len = len, .tag = builder->tag};
    bool ok = content_tag(builder->tag) || body_items(body, len, builder->tag == FMT_TAG_MAP, &head.count);
    uint8_t bytes[HEAD_ROOM];
    if (builder->tag == FMT_TAG_VALUE_MAP) {
        ok = ok && head.count % 2 == 0;
        head.count /= 2;
    }
    base_wcursor head_cur = {bytes, bytes + sizeof bytes};
    ok = ok && fmt_value_head_encode(&head, &head_cur);
    uint32_t head_len = (uint32_t)(head_cur.p - bytes);
    if (ok) memcpy(body - head_len, bytes, head_len);
    buf_mark_dirty(builder->ctx->pool, frame);
    buf_unfix(builder->ctx->pool, frame, BUF_EXCLUSIVE);
    if (!ok) return builder->status = CN_ERR_ARGUMENT;
    if (head_len + len > FMT_INLINE_VALUE_MAX) {
        cn_status status = builder_spill(builder);
        return builder->status = status != CN_OK ? status : finish_large(builder, out);
    }
    CN_TRY(builder_fix(builder, BUF_PIN, &builder->frame));
    base_cursor cur = {buf_data(builder->frame) + BODY_AT - head_len, buf_data(builder->frame) + BODY_AT + len};
    if (!val_decode(&cur, out)) {
        buf_unfix(builder->ctx->pool, builder->frame, BUF_PIN);
        builder->frame = nullptr;
        return builder->status = CN_ERR_ARGUMENT;
    }
    return CN_OK;
}

void val_builder_keep(struct val_builder *builder, val_ref *value, uint8_t bytes[FMT_INLINE_VALUE_MAX])
{
    if (builder->frame == nullptr) return;
    switch (value->tag) {
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
    case FMT_TAG_IRI:
    case FMT_TAG_VALUE_MAP:
    case FMT_TAG_OBJECT_PATH:
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_MAP:
    case FMT_TAG_PATH:
    case FMT_TAG_DECIMAL:
    case FMT_TAG_VECTOR:
    case FMT_TAG_RDF_LITERAL:
    case FMT_TAG_PROPERTY:
        CN_ASSERT(value->u.s.len <= FMT_INLINE_VALUE_MAX);
        if (value->u.s.len != 0) memcpy(bytes, value->u.s.ptr, value->u.s.len);
        value->u.s.ptr = bytes;
        break;
    default: break;
    }
    buf_unfix(builder->ctx->pool, builder->frame, BUF_PIN);
    builder->frame = nullptr;
}

void val_builder_close(struct val_builder *builder)
{
    if (!builder->open) return;
    if (builder->large) lob_write_abort(&builder->lob);
    if (builder->frame != nullptr) buf_unfix(builder->ctx->pool, builder->frame, BUF_PIN);
    tmp_pages_free(builder->ctx, builder->page, 1);
    *builder = (struct val_builder){0};
}

static const lob_loc *loc_of(const val_ref *value)
{
    return (const lob_loc *)(const void *)value->u.raw;
}

/* A large value's content follows its length. */
cn_status val_reader_open(struct val_reader *reader, const val_ref *value, struct run_ctx *ctx)
{
    *reader = (struct val_reader){.ctx = ctx};
    if (value->tag != FMT_TAG_LOB_REF) {
        if (!content_tag(value->tag)) return CN_ERR_TYPE;
        reader->value = *value;
        reader->len = value->u.s.len;
        return CN_OK;
    }
    const lob_loc *loc = loc_of(value);
    uint8_t head[10];
    uint32_t got = 0;
    if (!content_tag(loc->lob.inner_tag)) return CN_ERR_TYPE;
    CN_TRY(lob_read(ctx->pool, nullptr, loc, 0, head, sizeof head, &got));
    base_cursor cur = {head, head + got};
    if (!base_rd_leb128(&cur, &reader->len) || reader->len != loc->lob.len - (uint64_t)(cur.p - head))
        return CN_ERR_CORRUPT_PAGE;
    reader->value = *value;
    reader->skip = (uint64_t)(cur.p - head);
    return CN_OK;
}

/* At most cap bytes from off; CN_OK with *n 0 at the end. */
static cn_status reader_take(const struct val_reader *reader, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    uint64_t left = reader->len - off;
    *n = 0;
    if (left == 0) return CN_OK;
    if (reader->value.tag == FMT_TAG_LOB_REF)
        return lob_read(reader->ctx->pool, nullptr, loc_of(&reader->value), reader->skip + off, dst, cap, n);
    *n = (uint32_t)(left < cap ? left : cap);
    memcpy(dst, reader->value.u.s.ptr + off, *n);
    return CN_OK;
}

cn_status val_reader_read(struct val_reader *reader, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    CN_TRY(reader_take(reader, reader->pos, dst, cap, n));
    reader->pos += *n;
    return *n == 0 && cap != 0 ? CN_EOF : CN_OK;
}

static cn_status reader_read_at(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct val_reader *reader = src->ctx;
    CN_ASSERT(off <= src->len);
    return reader_take(reader, off, dst, cap, n);
}

cn_status val_src_open(struct base_src *out, struct val_reader *reader, const val_ref *value, struct run_ctx *ctx)
{
    *out = (struct base_src){0};
    CN_TRY(val_reader_open(reader, value, ctx));
    *out = (struct base_src){reader->len, reader_read_at, reader};
    return CN_OK;
}
