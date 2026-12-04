/* Large values and the elements of graph values through handles: a cn_lob reads a string or bytes cell of a batch in
 * pieces, a value reader opens the lob of a large scalar it is at, and cn_element_open walks a node's or a
 * relationship's labels and properties. A lob holds its batch alive through its parent handle, so its temp large
 * values stay until it is closed. */
#include "api_stmt.h"

enum : uint32_t { LOB_HEAD_BYTES = 10 };

static void lob_flag_set(struct api_batch *batch, bool *flag, bool value)
{
    batch_lock(batch);
    *flag = value;
    batch_unlock(batch);
}

/* Claims the flag: false when it was already set by an open lob of the same batch or reader. */
static bool lob_claim(struct api_batch *batch, bool *flag)
{
    batch_lock(batch);
    bool free_flag = !*flag;
    *flag = true;
    batch_unlock(batch);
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

static cn_status lob_read_task(struct api_batch *batch, const lob_loc *loc, uint64_t off, uint8_t *dst, uint32_t cap,
                               uint32_t *n)
{
    struct api_run *run = batch->run;
    struct lob_job job = {.pool = run->engine->pool, .loc = loc, .off = off, .dst = dst, .cap = cap};
    cn_status status = api_task_run(run->runtime->sch, lob_read_turn, &job);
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

static cn_status items_read_task(struct api_batch *batch, const struct val_items *items, bool key, uint64_t off,
                                 uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct items_job job = {.items = items, .key = key, .off = off, .dst = dst, .cap = cap};
    cn_status status = api_task_run(batch->run->runtime->sch, items_read_turn, &job);
    *n = job.n;
    return status;
}

/* A scalar whose content is bytes, read through a lob; a large path is read by the reader's steps instead. */
static bool lob_readable(uint8_t tag)
{
    return tag == FMT_TAG_STRING || tag == FMT_TAG_BYTES || tag == FMT_TAG_DECIMAL || tag == FMT_TAG_VECTOR ||
           tag == FMT_TAG_RDF_LITERAL;
}

/* Sets lob from a cell: a small string or bytes reads its own bytes; a large one reads its content length from the
 * head at the start of its stored bytes, and its content follows the head. Only path takes a large path. */
cn_status api_lob_fill(struct api_cell_lob *lob, const val_ref *cell, bool path)
{
    lob->items = nullptr;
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
    if (inner != FMT_TAG_STRING && inner != FMT_TAG_BYTES) {
        // Any other large value is its whole encoding after the tag, with no length head.
        lob->skip = 0;
        lob->len = loc->lob.len;
        return CN_OK;
    }
    uint8_t head[LOB_HEAD_BYTES];
    uint32_t got = 0;
    cn_status status = lob_read_task(lob->batch, loc, 0, head, sizeof head, &got);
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
    if (lob->items != nullptr) return items_read_task(lob->batch, lob->items, lob->key, off, dst, cap, n);
    return lob_read_task(lob->batch, &lob->loc, lob->skip + off, dst, cap, n);
}

/* Starts lob on a cell of batch, its flag claimed; the flag is cleared again when the fill fails. */
static cn_status lob_begin(struct api_batch *batch, bool *flag, struct api_cell_lob *lob, const val_ref *cell)
{
    if (!lob_claim(batch, flag)) return CN_ERR_RESULT_CREDIT;
    lob->batch = batch;
    lob->in_use = flag;
    cn_status status = api_lob_fill(lob, cell, false);
    if (status != CN_OK) lob_flag_set(batch, flag, false);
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
    status = batch_cell(batch, col, row, &cell);
    if (status == CN_OK) status = lob_begin(batch, &batch->lob_open, &batch->lob, &cell);
    if (status == CN_OK) {
        status = api_handle_new(runtime, CN_KIND_LOB, &batch->lob, api_slot_of(handle.v), &out->v);
        if (status != CN_OK) lob_flag_set(batch, &batch->lob_open, false);
    }
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
    if (status != CN_OK) base_error_set(&error, status, 0, "no string or bytes value at this cell, or a lob is open");
    return api_error_out(err, &error);
}

static cn_status lob_object(cn_lob handle, struct api_runtime **runtime, struct api_cell_lob **lob)
{
    void *object = nullptr;
    CN_TRY(api_enter(runtime));
    cn_status status = api_acquire(*runtime, handle.v, CN_KIND_LOB, &object);
    if (status != CN_OK) api_leave();
    *lob = object;
    return status;
}

static void lob_end(struct api_runtime *runtime, cn_lob handle)
{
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
            status = want == 0 ? CN_OK : api_lob_piece(lob, offset, buf, want, n);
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
    return api_handle_close(handle.v, CN_KIND_LOB, nullptr);
}

void api_lob_destroy(struct api_runtime *, void *object)
{
    struct api_cell_lob *lob = object;
    lob_flag_set(lob->batch, lob->in_use, false);
}

/* A lob on the last key or value of the long container the reader is in: read through that container's items. */
static cn_status item_lob_begin(struct api_reader *reader)
{
    const bool key = reader->item_part == 1;
    const val_ref *item = key ? &reader->key : &reader->item;
    struct api_cell_lob *lob = &reader->lob;
    if (!lob_readable(item->tag)) return CN_ERR_TYPE;
    if (!lob_claim(reader->batch, &reader->lob_open)) return CN_ERR_RESULT_CREDIT;
    lob->batch = reader->batch;
    lob->in_use = &reader->lob_open;
    lob->large = item->u.s.ptr == nullptr;
    lob->bytes = item->u.s.ptr;
    lob->skip = 0;
    lob->len = item->u.s.len;
    lob->items = lob->large ? api_reader_items(reader, reader->long_depth - 1) : nullptr;
    lob->key = key;
    return CN_OK;
}

cn_status cn_value_reader_lob(cn_value_reader handle, cn_lob *out)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    if (out == nullptr) return CN_ERR_ARGUMENT;
    out->v = 0;
    CN_TRY(api_enter(&runtime));
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_VALUE_READER, &object);
    if (status == CN_OK) {
        struct api_reader *reader = object;
        if (reader->long_depth != 0 && reader->item_part != 0) {
            status = item_lob_begin(reader);
            if (status == CN_OK) {
                status = api_handle_new(runtime, CN_KIND_LOB, &reader->lob, api_slot_of(handle.v), &out->v);
                if (status != CN_OK) lob_flag_set(reader->batch, &reader->lob_open, false);
            }
        } else if (reader->state != READER_TOP_DONE || reader->top.tag != FMT_TAG_LOB_REF) {
            status = CN_ERR_MISUSE;
        } else {
            status = lob_begin(reader->batch, &reader->lob_open, &reader->lob, &reader->top);
            if (status == CN_OK)
                status = api_handle_new(runtime, CN_KIND_LOB, &reader->lob, api_slot_of(handle.v), &out->v);
            if (status != CN_OK) lob_flag_set(reader->batch, &reader->lob_open, false);
        }
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return status;
}

/* The element's labels, properties or one property, as a value reader: the walk the engine runs for the same parts
 * of a node or relationship. */
cn_status cn_element_open(cn_batch handle, const cn_value *element, uint32_t part, const char *key, uint64_t key_len,
                          cn_value_reader *out, cn_error *err)
{
    struct base_error error;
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
    (void)handle;
    (void)key;
    (void)key_len;
    return lob_error(&error, CN_ERR_UNSUPPORTED, "element parts are not readable yet", err);
}
