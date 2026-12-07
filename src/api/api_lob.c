/* Large values and the elements of graph values through handles: a cn_lob reads a string or bytes cell of a batch in
 * pieces, a large decimal as its text and a large RDF literal as its lexical form; a value reader opens the lob of a
 * large scalar it is at, and cn_element_open walks a node's or a relationship's labels and properties. A lob holds its
 * batch alive through its parent handle, so its temp large values stay until it is closed. */
#include "api_stmt.h"
#include "store.h"

enum : uint32_t { LOB_HEAD_BYTES = 10 };

static void lob_flag_set(struct api_value_ctx *vc, bool *flag, bool value)
{
    api_vc_lock(vc);
    *flag = value;
    api_vc_unlock(vc);
}

/* Claims the flag: false when it was already set by an open lob of the same batch or reader. */
static bool lob_claim(struct api_value_ctx *vc, bool *flag)
{
    api_vc_lock(vc);
    bool free_flag = !*flag;
    *flag = true;
    api_vc_unlock(vc);
    return free_flag;
}

struct lob_job {
    buf_pool *pool;
    const lob_loc *loc;
    uint64_t off;
    uint8_t *dst;
    uint32_t cap;
    uint32_t n;
};

/* Pages are read by a worker: the buffer pool keys its per-thread state by the worker slot. */
static enum sch_turn_result lob_read_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    struct lob_job *job = state;
    *status = lob_read(job->pool, nullptr, job->loc, job->off, job->dst, job->cap, &job->n);
    return SCH_DONE;
}

static cn_status lob_read_task(const struct api_value_ctx *vc, const lob_loc *loc, uint64_t off, uint8_t *dst,
                               uint32_t cap, uint32_t *n)
{
    struct lob_job job = {.pool = vc->run->engine->pool, .loc = loc, .off = off, .dst = dst, .cap = cap};
    cn_status status = api_vc_task(vc, lob_read_turn, &job);
    *n = job.n;
    return status;
}

struct items_job {
    const struct val_items *items;
    bool key;
    uint64_t off;
    uint8_t *dst;
    uint32_t cap;
    uint32_t n;
};

static enum sch_turn_result items_read_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    struct items_job *job = state;
    *status = CN_OK;
    while (job->n < job->cap) {
        uint32_t got = 0;
        *status = val_items_read(job->items, job->key, job->off + job->n, job->dst + job->n, job->cap - job->n, &got);
        if (*status != CN_OK || got == 0) break;
        job->n += got;
    }
    return SCH_DONE;
}

static cn_status items_read_task(const struct api_value_ctx *vc, const struct val_items *items, bool key,
                                 uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct items_job job = {.items = items, .key = key, .off = off, .dst = dst, .cap = cap};
    cn_status status = api_vc_task(vc, items_read_turn, &job);
    *n = job.n;
    return status;
}

/* A scalar whose content is bytes, read through a lob; a large path is read by the reader's steps instead. */
static bool lob_readable(uint8_t tag)
{
    return tag == FMT_TAG_STRING || tag == FMT_TAG_BYTES || tag == FMT_TAG_DECIMAL || tag == FMT_TAG_VECTOR ||
           tag == FMT_TAG_RDF_LITERAL;
}

static const uint32_t pow10[9] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000};

/* Exactly n bytes of the stored encoding at off. */
static cn_status raw_take(struct api_cell_lob *lob, uint64_t off, uint8_t *dst, uint32_t n)
{
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        cn_status status = api_lob_piece(lob, off + done, dst + done, n - done, &got);
        if (status == CN_EOF || (status == CN_OK && got == 0)) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(status);
        done += got;
    }
    return CN_OK;
}

/* The text of val_text: plain when the exponent is at most 0 and the adjusted exponent at least -6, else one digit,
 * the others after a point, and E with the signed adjusted exponent. */
static cn_status decimal_layout(struct api_cell_lob *lob)
{
    struct api_dec_text *dec = &lob->dec;
    uint8_t head[19], top[4];
    const uint32_t n = lob->len < sizeof head ? (uint32_t)lob->len : (uint32_t)sizeof head;
    CN_TRY(raw_take(lob, 0, head, n));
    base_cursor cur = {head + 9, head + n};
    *dec = (struct api_dec_text){0};
    if (n < 10 || head[0] > 1 || !base_rd_leb128(&cur, &dec->n_limbs) || dec->n_limbs == 0) return CN_ERR_CORRUPT_PAGE;
    dec->limbs_at = (uint64_t)(cur.p - head);
    if (dec->n_limbs != (lob->len - dec->limbs_at) / 4 || (lob->len - dec->limbs_at) % 4 != 0) return CN_ERR_CORRUPT_PAGE;
    CN_TRY(raw_take(lob, dec->limbs_at + 4 * (dec->n_limbs - 1), top, 4));
    const uint32_t limb = (uint32_t)top[0] | (uint32_t)top[1] << 8 | (uint32_t)top[2] << 16 | (uint32_t)top[3] << 24;
    if (limb == 0) return CN_ERR_CORRUPT_PAGE;
    dec->top_digits = 1;
    while (dec->top_digits < 9 && limb >= pow10[dec->top_digits]) dec->top_digits++;
    dec->digits = dec->top_digits + 9 * (dec->n_limbs - 1);
    int64_t scale = 0;
    memcpy(&scale, head + 1, sizeof scale);
    if (head[0]) dec->prefix[dec->prefix_len++] = '-';
    const uint64_t len = dec->digits;
    const bool below = scale >= 0 && (uint64_t)scale > len - 1;
    uint64_t magnitude = below ? (uint64_t)scale - (len - 1) : len - 1 - (uint64_t)scale;
    if (scale >= 0 && (!below || magnitude <= 6)) {
        dec->split = (uint64_t)scale < len ? len - (uint64_t)scale : 0;
        if (dec->split == 0) {
            dec->prefix[dec->prefix_len++] = '0';
            dec->prefix[dec->prefix_len++] = '.';
            dec->zeros = (uint64_t)scale - len;
            dec->split = len;
        } else {
            dec->mid = dec->split < len;
        }
    } else {
        dec->split = 1;
        dec->mid = len > 1;
        uint8_t back[20];
        uint32_t k = 0;
        do back[k++] = (uint8_t)('0' + magnitude % 10);
        while ((magnitude /= 10) != 0);
        dec->suffix[dec->suffix_len++] = 'E';
        dec->suffix[dec->suffix_len++] = below ? '-' : '+';
        while (k > 0) dec->suffix[dec->suffix_len++] = back[--k];
    }
    lob->len = dec->prefix_len + dec->zeros + len + dec->mid + dec->suffix_len;
    lob->text = true;
    return CN_OK;
}

/* Up to cap digits from digit first, read a run of limbs at a time. */
static cn_status digits_read(struct api_cell_lob *lob, uint64_t first, uint8_t *dst, uint32_t cap)
{
    const struct api_dec_text *dec = &lob->dec;
    enum : uint32_t { LIMBS = 256 };
    uint8_t limbs[4 * LIMBS];
    for (uint32_t done = 0; done < cap;) {
        // Digit i sits at place p = digits - 1 - i from the right: limb p / 9, power p % 9.
        const uint64_t place = dec->digits - 1 - (first + done);
        const uint64_t high = place / 9;
        const uint64_t low = high + 1 >= LIMBS ? high + 1 - LIMBS : 0;
        CN_TRY(raw_take(lob, dec->limbs_at + 4 * low, limbs, (uint32_t)(4 * (high - low + 1))));
        for (uint64_t p = place; done < cap && p / 9 >= low; p--) {
            const uint8_t *at = limbs + 4 * (p / 9 - low);
            const uint32_t limb = (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
            dst[done++] = (uint8_t)('0' + limb / pow10[p % 9] % 10);
            if (p == 0) break;
        }
    }
    return CN_OK;
}

/* Up to cap bytes of a large decimal's text from off, its parts in order. */
static cn_status text_read(struct api_cell_lob *lob, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct api_dec_text *dec = &lob->dec;
    const uint64_t ends[6] = {dec->prefix_len, dec->prefix_len + dec->zeros, dec->prefix_len + dec->zeros + dec->split,
                              dec->prefix_len + dec->zeros + dec->split + dec->mid,
                              dec->prefix_len + dec->zeros + dec->digits + dec->mid, lob->len};
    *n = 0;
    uint64_t start = 0;
    for (uint32_t part = 0; part < 6 && *n < cap; start = ends[part++]) {
        if (off + *n >= ends[part]) continue;
        const uint64_t at = off + *n - start;
        const uint32_t take = ends[part] - (off + *n) < cap - *n ? (uint32_t)(ends[part] - (off + *n)) : cap - *n;
        uint8_t *out = dst + *n;
        if (part == 0) memcpy(out, dec->prefix + at, take);
        if (part == 1) memset(out, '0', take);
        if (part == 2) CN_TRY(digits_read(lob, at, out, take));
        if (part == 3) *out = '.';
        if (part == 4) CN_TRY(digits_read(lob, dec->split + at, out, take));
        if (part == 5) memcpy(out, dec->suffix + at, take);
        *n += take;
    }
    return CN_OK;
}

/* A large decimal reads as its text, a large RDF literal as its lexical form after its length head; the others as
 * their encoding. */
static cn_status lob_typed(struct api_cell_lob *lob, uint8_t inner)
{
    lob->text = false;
    if (inner == FMT_TAG_DECIMAL) return decimal_layout(lob);
    if (inner != FMT_TAG_RDF_LITERAL) return CN_OK;
    uint8_t head[LOB_HEAD_BYTES];
    const uint32_t n = lob->len < sizeof head ? (uint32_t)lob->len : (uint32_t)sizeof head;
    CN_TRY(raw_take(lob, 0, head, n));
    base_cursor cur = {head, head + n};
    uint64_t len = 0;
    if (!base_rd_leb128(&cur, &len) || len > lob->len - (uint64_t)(cur.p - head)) return CN_ERR_CORRUPT_PAGE;
    lob->skip += (uint64_t)(cur.p - head);
    lob->len = len;
    return CN_OK;
}

/* Sets lob from a cell: a small string or bytes reads its own bytes; a large one reads its content length from the
 * head at the start of its stored bytes, and its content follows the head. Only path takes a large path. */
cn_status api_lob_fill(struct api_cell_lob *lob, const val_ref *cell, bool path)
{
    lob->items = nullptr;
    lob->text = false;
    if (cell->tag == FMT_TAG_STRING || cell->tag == FMT_TAG_BYTES) {
        lob->large = false;
        lob->bytes = cell->u.s.ptr;
        lob->skip = 0;
        lob->len = cell->u.s.len;
        return CN_OK;
    }
    if (cell->tag != FMT_TAG_LOB_REF) return CN_ERR_TYPE;
    const lob_loc *loc = (const lob_loc *)(const void *)cell->u.raw;
    const uint8_t inner = loc->lob.inner_tag;
    if (inner == FMT_TAG_PATH ? !path : !lob_readable(inner)) return CN_ERR_TYPE;
    lob->large = true;
    lob->loc = *loc;
    lob->bytes = nullptr;
    lob->skip = 0;
    if (inner != FMT_TAG_STRING && inner != FMT_TAG_BYTES) {
        // Any other large value is its whole encoding after the tag, with no length head.
        lob->skip = 0;
        lob->len = loc->lob.len;
        return lob_typed(lob, inner);
    }
    uint8_t head[LOB_HEAD_BYTES];
    uint32_t got = 0;
    cn_status status = lob_read_task(lob->vc, loc, 0, head, sizeof head, &got);
    if (status != CN_OK) return status == CN_EOF ? CN_ERR_CORRUPT_PAGE : status;
    base_cursor cur = {head, head + got};
    uint64_t len = 0;
    if (!base_rd_leb128(&cur, &len) || len != loc->lob.len - (uint64_t)(cur.p - head)) return CN_ERR_CORRUPT_PAGE;
    lob->skip = (uint64_t)(cur.p - head);
    lob->len = len;
    return CN_OK;
}

/* Up to cap bytes of a large lob from off: through the items of a long level, or the stored bytes. */
cn_status api_lob_piece(struct api_cell_lob *lob, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    if (lob->items != nullptr) return items_read_task(lob->vc, lob->items, lob->key, lob->skip + off, dst, cap, n);
    return lob_read_task(lob->vc, &lob->loc, lob->skip + off, dst, cap, n);
}

/* Starts lob on a cell read through vc, its flag claimed; the flag is cleared again when the fill fails. */
static cn_status lob_begin(struct api_value_ctx *vc, bool *flag, struct api_cell_lob *lob, const val_ref *cell)
{
    if (!lob_claim(vc, flag)) return CN_ERR_RESULT_CREDIT;
    lob->vc = vc;
    lob->in_use = flag;
    cn_status status = api_lob_fill(lob, cell, false);
    if (status != CN_OK) lob_flag_set(vc, flag, false);
    return status;
}

static cn_status lob_error(struct base_error *error, cn_status status, const char *message, cn_error *err)
{
    base_error_set(error, status, 0, message);
    return api_error_out(err, error);
}

cn_status cn_lob_open(cn_batch handle, uint32_t col, uint32_t row, cn_lob *out, cn_error *err)
{
    struct base_error error;
    struct api_runtime *runtime = nullptr;
    struct api_batch *batch = nullptr;
    void *object = nullptr;
    val_ref cell;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr) return lob_error(&error, CN_ERR_ARGUMENT, "out is null", err);
    out->v = 0;
    cn_status status = api_enter(&runtime);
    if (status == CN_OK) {
        status = api_acquire(runtime, handle.v, CN_KIND_BATCH, &object);
        if (status != CN_OK) api_leave();
    }
    if (status != CN_OK) return lob_error(&error, status, "the batch handle is closed, or a wrong thread called", err);
    batch = object;
    status = batch_cell(batch, col, row, false, &cell);
    if (status == CN_OK) status = lob_begin(&batch->vc, &batch->lob_open, &batch->lob, &cell);
    if (status == CN_OK) {
        status = api_handle_new(runtime, CN_KIND_LOB, &batch->lob, api_slot_of(handle.v), &out->v);
        if (status != CN_OK) lob_flag_set(&batch->vc, &batch->lob_open, false);
    }
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
    if (status != CN_OK) base_error_set(&error, status, 0, "no string, bytes or large value at this cell, or a lob is open");
    return api_error_out(err, &error);
}

/* The lob the handle names, a host call's argument lob without entering the API: runtime stays nullptr then. */
static cn_status lob_object(cn_lob handle, struct api_runtime **runtime, struct api_cell_lob **lob)
{
    void *object = nullptr;
    if ((*lob = api_fn_lob(handle.v)) != nullptr) return CN_OK;
    CN_TRY(api_enter(runtime));
    cn_status status = api_acquire(*runtime, handle.v, CN_KIND_LOB, &object);
    if (status != CN_OK) api_leave();
    *lob = object;
    return status;
}

static void lob_end(struct api_runtime *runtime, cn_lob handle)
{
    if (runtime == nullptr) return;
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
}

cn_status cn_lob_size(cn_lob handle, uint64_t *bytes)
{
    struct api_runtime *runtime = nullptr;
    struct api_cell_lob *lob = nullptr;
    if (bytes == nullptr) return CN_ERR_ARGUMENT;
    *bytes = 0;
    CN_TRY(lob_object(handle, &runtime, &lob));
    *bytes = lob->len;
    lob_end(runtime, handle);
    return CN_OK;
}

cn_status cn_lob_read(cn_lob handle, uint64_t offset, void *buf, uint32_t cap, uint32_t *n, cn_error *err)
{
    struct base_error error;
    struct api_runtime *runtime = nullptr;
    struct api_cell_lob *lob = nullptr;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (n == nullptr) return lob_error(&error, CN_ERR_ARGUMENT, "n is null", err);
    *n = 0;
    if (buf == nullptr && cap != 0) return lob_error(&error, CN_ERR_ARGUMENT, "buf is null", err);
    cn_status status = lob_object(handle, &runtime, &lob);
    if (status != CN_OK) return lob_error(&error, status, "the lob handle is closed, or a wrong thread called", err);
    if (offset > lob->len) {
        status = CN_ERR_ARGUMENT;
    } else {
        uint64_t left = lob->len - offset;
        uint32_t want = left < cap ? (uint32_t)left : cap;
        if (lob->large) {
            status = want == 0 ? CN_OK
                     : lob->text ? text_read(lob, offset, buf, want, n)
                                 : api_lob_piece(lob, offset, buf, want, n);
            if (status == CN_EOF) status = CN_OK;
        } else {
            memcpy(buf, lob->bytes + offset, want);
            *n = want;
        }
    }
    lob_end(runtime, handle);
    if (status != CN_OK) base_error_set(&error, status, 0, "the read is past the end of the value");
    return api_error_out(err, &error);
}

cn_status cn_lob_close(cn_lob handle)
{
    struct api_cell_lob *lob = api_fn_lob(handle.v);
    if (lob == nullptr) return api_handle_close(handle.v, CN_KIND_LOB, nullptr);
    lob_flag_set(lob->vc, lob->in_use, false);
    return CN_OK;
}

struct api_cell_lob *api_fn_lob(uint64_t handle)
{
    if (handle != API_FN_LOB(api_slot_of(handle))) return nullptr;
    struct api_reader *reader = api_fn_reader(API_FN_READER(api_slot_of(handle)));
    return reader != nullptr && reader->lob_open ? &reader->lob : nullptr;
}

void api_lob_destroy(struct api_runtime *, void *object)
{
    struct api_cell_lob *lob = object;
    lob_flag_set(lob->vc, lob->in_use, false);
}

/* A lob on the last key or value of the long container the reader is in: read through that container's items. */
static cn_status item_lob_begin(struct api_reader *reader)
{
    const bool key = reader->item_part == 1;
    const val_ref *item = key ? &reader->key : &reader->item;
    struct api_cell_lob *lob = &reader->lob;
    if (!lob_readable(item->tag)) return CN_ERR_TYPE;
    if (!lob_claim(reader->vc, &reader->lob_open)) return CN_ERR_RESULT_CREDIT;
    lob->vc = reader->vc;
    lob->in_use = &reader->lob_open;
    lob->large = item->u.s.ptr == nullptr;
    lob->bytes = item->u.s.ptr;
    lob->skip = 0;
    lob->len = item->u.s.len;
    lob->items = lob->large ? api_reader_items(reader, reader->long_depth - 1) : nullptr;
    lob->key = key;
    lob->text = false;
    if (!lob->large) return CN_OK;
    cn_status status = lob_typed(lob, item->tag);
    if (status != CN_OK) lob_flag_set(reader->vc, &reader->lob_open, false);
    return status;
}

/* The reader's lob begun: on the last key or value of its long container, or on its large top. */
static cn_status reader_lob_begin(struct api_reader *reader)
{
    if (reader->long_depth != 0 && reader->item_part != 0) return item_lob_begin(reader);
    if (reader->state != READER_TOP_DONE || reader->top.tag != FMT_TAG_LOB_REF) return CN_ERR_MISUSE;
    return lob_begin(reader->vc, &reader->lob_open, &reader->lob, &reader->top);
}

cn_status cn_value_reader_lob(cn_value_reader handle, cn_lob *out)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    if (out == nullptr) return CN_ERR_ARGUMENT;
    out->v = 0;
    struct api_reader *fn_reader = api_fn_reader(handle.v);
    if (fn_reader != nullptr) {
        CN_TRY(reader_lob_begin(fn_reader));
        out->v = API_FN_LOB(fn_reader->fn_arg);
        return CN_OK;
    }
    CN_TRY(api_enter(&runtime));
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_VALUE_READER, &object);
    if (status == CN_OK) {
        struct api_reader *reader = object;
        status = reader_lob_begin(reader);
        if (status == CN_OK) {
            status = api_handle_new(runtime, CN_KIND_LOB, &reader->lob, api_slot_of(handle.v), &out->v);
            if (status != CN_OK) lob_flag_set(reader->vc, &reader->lob_open, false);
        }
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return status;
}

/* An element part built on a worker at the batch's view: labels as a list of strings, properties as a list of names
 * and values in turn, one property as itself. */
struct element_job {
    struct api_reader *reader;
    struct txn *txn;
    struct store_owner owner;
    uint32_t part;
    cn_slice key;
    struct val_builder builder;
};

struct builder_sink {
    struct val_sink base;
    struct val_builder *builder;
};

static cn_status builder_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return val_builder_append(((struct builder_sink *)(void *)sink)->builder, (cn_slice){bytes, n});
}

struct count_sink {
    struct val_sink base;
    uint64_t len;
};

static cn_status count_write(struct val_sink *sink, const uint8_t *, uint32_t n)
{
    ((struct count_sink *)(void *)sink)->len += n;
    return CN_OK;
}

static cn_status element_append(struct element_job *job, const uint8_t *bytes, uint32_t n)
{
    return val_builder_append(&job->builder, (cn_slice){bytes, n});
}

/* A name of any length as a string item: its length is read first, then its bytes. */
static cn_status name_item(struct element_job *job, uint8_t kind, uint64_t id)
{
    struct count_sink count = {{count_write}, 0};
    struct builder_sink content = {{builder_write}, &job->builder};
    uint8_t head[11] = {FMT_TAG_STRING};
    base_wcursor cur = {head + 1, head + sizeof head};
    CN_TRY(store_name_get(job->txn, kind, id, &count.base));
    if (!base_wr_leb128(&cur, count.len)) return CN_ERR_INTERNAL;
    CN_TRY(element_append(job, head, (uint32_t)(cur.p - head)));
    return store_name_get(job->txn, kind, id, &content.base);
}

static cn_status element_label(void *ctx, uint64_t label)
{
    struct element_job *job = ctx;
    return name_item(job, job->owner.kind == FMT_TAG_NODE ? FMT_NAME_LABEL : FMT_NAME_RTYPE, label);
}

/* A property's value as a whole item: its inline encoding, or a stored large value's tag and stored bytes. */
static cn_status value_item(struct element_job *job, cn_slice enc, bool is_lob)
{
    if (!is_lob) return element_append(job, enc.ptr, (uint32_t)enc.len);
    lob_loc loc;
    uint8_t piece[2048];
    CN_TRY(store_row_lob(job->txn, enc, &loc));
    CN_TRY(element_append(job, &loc.lob.inner_tag, 1));
    for (uint64_t off = 0; off < loc.lob.len;) {
        uint32_t n = 0;
        cn_status status = lob_read(job->reader->ctx.pool, nullptr, &loc, off, piece, sizeof piece, &n);
        if (status == CN_EOF || (status == CN_OK && n == 0)) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(status);
        CN_TRY(element_append(job, piece, n));
        off += n;
    }
    return CN_OK;
}

static cn_status element_prop(void *ctx, uint64_t prop, cn_slice enc, bool is_lob)
{
    struct element_job *job = ctx;
    CN_TRY(name_item(job, FMT_NAME_PROPERTY, prop));
    return value_item(job, enc, is_lob);
}

static cn_status element_seen(void *, uint64_t)
{
    return CN_OK;
}

/* One property: the reader's top is its value, null when the element has none. */
static cn_status element_one(struct element_job *job)
{
    struct api_reader *reader = job->reader;
    const struct base_src name = base_src_slice(&job->key);
    bool found = false, is_lob = false;
    uint64_t prop = 0;
    uint32_t len = 0;
    uint8_t value[FMT_INLINE_VALUE_MAX + 1];
    CN_TRY(store_name_find(job->txn, FMT_NAME_PROPERTY, &name, &found, &prop));
    reader->top = (val_ref){.tag = FMT_TAG_NULL};
    // A name no element has: the element must still be visible.
    if (!found) return store_element_labels(job->txn, &job->owner, element_seen, nullptr);
    CN_TRY(store_element_prop(job->txn, &job->owner, prop, value, &len, &is_lob, &found));
    if (!found) return CN_OK;
    if (is_lob) {
        lob_loc loc;
        CN_TRY(store_row_lob(job->txn, (cn_slice){value, len}, &loc));
        reader->top.tag = FMT_TAG_LOB_REF;
        memcpy(reader->top.u.raw, &loc, sizeof loc);
        return CN_OK;
    }
    if (len > sizeof reader->element_body) return CN_ERR_CORRUPT_PAGE;
    memcpy(reader->element_body, value, len);
    base_cursor cur = {reader->element_body, reader->element_body + len};
    return val_decode(&cur, &reader->top) && cur.p == cur.end ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

static cn_status element_build(struct element_job *job)
{
    struct api_reader *reader = job->reader;
    if (job->part == CN_PART_PROPERTY) return element_one(job);
    CN_TRY(val_builder_init(&job->builder, &reader->ctx, FMT_TAG_LIST));
    CN_TRY(job->part == CN_PART_LABELS ? store_element_labels(job->txn, &job->owner, element_label, job)
                                       : store_element_props(job->txn, &job->owner, element_prop, job));
    val_ref built;
    CN_TRY(val_builder_finish(&job->builder, &built));
    reader->pairs = job->part == CN_PART_PROPERTIES;
    if (built.tag == FMT_TAG_LOB_REF) {
        memcpy(&reader->element, built.u.raw, sizeof reader->element);
        reader->element_lob = true;
        reader->top = built;
        return CN_OK;
    }
    if (built.u.s.len > sizeof reader->element_body) return CN_ERR_INTERNAL;
    memcpy(reader->element_body, built.u.s.ptr, built.u.s.len);
    reader->top = (val_ref){.tag = built.tag, .u.s = {reader->element_body, built.u.s.len}};
    return CN_OK;
}

static enum sch_turn_result element_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    (void)wait;
    struct element_job *job = state;
    *status = element_build(job);
    val_builder_close(&job->builder);
    return SCH_DONE;
}

/* The transaction the batch's elements are read at: its run's view, or the connection's transaction the statement ran
 * in while it is open, which takes the connection's call (*conn set). */
static cn_status element_txn(struct api_run *run, struct api_conn **conn, struct txn **txn)
{
    *conn = nullptr;
    *txn = run->view;
    if (*txn != nullptr) return CN_OK;
    if (run->own_txn) return CN_ERR_HANDLE_CLOSED;
    CN_TRY(api_call_begin(run->conn));
    if (run->conn->txn == nullptr || run->conn->txn_seq != run->txn_seq) {
        api_call_end(run->conn);
        return CN_ERR_HANDLE_CLOSED;
    }
    *conn = run->conn;
    *txn = run->conn->txn;
    return CN_OK;
}

static const char *element_message(cn_status status)
{
    switch (status) {
    case CN_ERR_HANDLE_CLOSED: return "the transaction this batch read its elements in has ended";
    case CN_ERR_BUSY_CONNECTION: return "another call runs on this batch's connection";
    case CN_ERR_ENTITY_NOT_FOUND: return "the element is not visible at this batch's view";
    case CN_ERR_RESULT_CREDIT: return "the result's memory has no room for another reader";
    default: return "the element part could not be read";
    }
}

/* The element's labels, properties or one property, as a value reader over a value built at the batch's view. */
cn_status cn_element_open(cn_batch handle, const cn_value *element, uint32_t part, const char *key, uint64_t key_len,
                          cn_value_reader *out, cn_error *err)
{
    struct base_error error;
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr) return lob_error(&error, CN_ERR_ARGUMENT, "out is null", err);
    out->v = 0;
    if (element == nullptr) return lob_error(&error, CN_ERR_ARGUMENT, "element is null", err);
    if (element->type != CN_TYPE_NODE && element->type != CN_TYPE_RELATIONSHIP)
        return lob_error(&error, CN_ERR_TYPE, "the element is neither a node nor a relationship", err);
    if (part != CN_PART_LABELS && part != CN_PART_PROPERTIES && part != CN_PART_PROPERTY)
        return lob_error(&error, CN_ERR_ARGUMENT, "no such element part", err);
    if (part == CN_PART_PROPERTY && key == nullptr && key_len != 0)
        return lob_error(&error, CN_ERR_ARGUMENT, "key is null", err);
    struct element_job job = {.part = part, .key = {(const uint8_t *)key, key_len}};
    job.owner.kind = element->type == CN_TYPE_NODE ? FMT_TAG_NODE : FMT_TAG_RELATIONSHIP;
    if (element->type == CN_TYPE_NODE) {
        job.owner.graph = element->u.node.graph;
        job.owner.node = element->u.node.id;
    } else {
        job.owner.graph = element->u.relationship.graph;
        job.owner.node = element->u.relationship.start;
        job.owner.dst = element->u.relationship.end;
        job.owner.rel_id = element->u.relationship.id;
        memcpy(&job.owner.type, element->u.raw + 32, sizeof job.owner.type);
    }
    cn_status status = api_enter(&runtime);
    if (status == CN_OK) {
        status = api_acquire(runtime, handle.v, CN_KIND_BATCH, &object);
        if (status != CN_OK) api_leave();
    }
    if (status != CN_OK) return lob_error(&error, status, "the batch handle is closed, or a wrong thread called", err);
    struct api_batch *batch = object;
    struct api_conn *conn = nullptr;
    status = element_txn(batch->vc.run, &conn, &job.txn);
    const val_ref none = {.tag = FMT_TAG_NULL};
    if (status == CN_OK && (job.reader = api_reader_claim(&batch->vc, &batch->reader, &none)) == nullptr)
        status = CN_ERR_RESULT_CREDIT;
    if (status == CN_OK) {
        status = api_task_run(runtime->sch, element_turn, &job);
        job.reader->cur = (base_cursor){job.reader->top.u.s.ptr, job.reader->top.u.s.ptr};
        job.reader->base = job.reader->top.u.s.ptr;
        if (status == CN_OK)
            status = api_handle_new(runtime, CN_KIND_VALUE_READER, job.reader, api_slot_of(handle.v), &out->v);
        if (status != CN_OK) api_reader_destroy(runtime, job.reader);
    }
    if (conn != nullptr) api_call_end(conn);
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
    if (status != CN_OK) base_error_set(&error, status, 0, element_message(status));
    return api_error_out(err, &error);
}
