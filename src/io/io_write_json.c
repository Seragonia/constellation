/* JSON Lines and JSON: each row an object keyed by the column names, a line of its own, or an element of one array.
 * Values take the forms the JSON Lines reader reads back: null, booleans, integers, floats with a point or an
 * exponent, strings, arrays for lists and objects for maps; a temporal column is its ISO text, which reads back when
 * the column is declared, as in CSV. Lists and maps nest to any depth without the C stack: an inline one is walked
 * through its encoding with a frame per level, a large one through two val_items slots and, deeper, their marks. */
#include <math.h>
#include <stddef.h>
#include <string.h>

#include "io_write.h"
#include "pc.h"

enum : uint32_t { JSON_INLINE_DEPTH = FMT_INLINE_VALUE_MAX / 2, JSON_PIECE = 2048 };

/* An inline container being written: where its next item is, and how many items (a map's keys counted) are left. */
struct json_frame {
    const uint8_t *p, *end;
    uint32_t left;
    bool map, first;
};

/* A large container being written. */
struct json_level {
    bool map, first;
};

struct json_saved {
    struct val_items_mark mark;
    struct json_level level;
};

struct io_json_write {
    mem_slab slab;
    struct pc_stack saved; /* the large levels two and more above the one being read */
    bool saved_open;
    struct json_level level[2];
    struct val_items items[2];
    struct json_frame frames[JSON_INLINE_DEPTH];
    uint8_t piece[JSON_PIECE];
};
static_assert(sizeof(struct io_json_write) <= MEM_SLAB_BYTES);

static cn_status put_cstr(struct io_write_state *w, const char *text)
{
    return io_write_put(w, (const uint8_t *)text, strlen(text));
}

struct plain_sink {
    struct val_sink base;
    struct io_write_state *w;
};

static cn_status plain_write(struct val_sink *base, const uint8_t *bytes, uint32_t n)
{
    return io_write_put(((struct plain_sink *)(void *)base)->w, bytes, n);
}

static bool is_temporal(uint8_t tag)
{
    return tag == FMT_TAG_DATE || tag == FMT_TAG_LOCAL_TIME || tag == FMT_TAG_TIME || tag == FMT_TAG_LOCAL_DATETIME ||
           tag == FMT_TAG_DATETIME || tag == FMT_TAG_DURATION;
}

/* A value that is not a container. A temporal reads back only as a declared column, so not inside a list or map. */
static cn_status json_scalar(struct io_write_state *w, const val_ref *v, bool nested)
{
    struct plain_sink sink = {.base.write = plain_write, .w = w};
    switch (v->tag) {
    case FMT_TAG_NULL:
    case FMT_TAG_UNBOUND: return put_cstr(w, "null");
    case FMT_TAG_TRUE: return put_cstr(w, "true");
    case FMT_TAG_FALSE: return put_cstr(w, "false");
    case FMT_TAG_INTEGER: return val_text(v, VAL_TEXT_PLAIN, &sink.base);
    case FMT_TAG_FLOAT:
        if (!isfinite(v->u.f))
            return io_write_lossy(w, "holds NaN or an infinity, which JSON cannot hold");
        return val_float_text(v->u.f, &sink.base);
    case FMT_TAG_STRING: return io_write_json_string(w, v);
    default: break;
    }
    if (v->tag == FMT_TAG_LOB_REF && ((const lob_loc *)(const void *)v->u.raw)->lob.inner_tag == FMT_TAG_STRING)
        return io_write_json_string(w, v);
    if (is_temporal(v->tag) && !nested) {
        CN_TRY(io_write_put(w, (const uint8_t *)"\"", 1));
        CN_TRY(val_text(v, VAL_TEXT_PLAIN, &sink.base));
        return io_write_put(w, (const uint8_t *)"\"", 1);
    }
    if (is_temporal(v->tag))
        return io_write_lossy(w, "holds a date, time or duration in a list or map, which JSON reads back as a string");
    return io_write_lossy(w, "holds a value of a type JSON cannot hold");
}

static cn_status item_open(struct io_write_state *w, bool map, bool *first)
{
    *first = true;
    return io_write_put(w, (const uint8_t *)(map ? "{" : "["), 1);
}

/* Before an item: the comma, and in a map the key and its colon. */
static cn_status item_sep(struct io_write_state *w, bool *first)
{
    if (*first) {
        *first = false;
        return CN_OK;
    }
    return io_write_put(w, (const uint8_t *)",", 1);
}

/* An inline list or map, its bytes stable while it is written. */
static cn_status json_inline(struct io_write_state *w, const val_ref *top)
{
    struct json_frame *frames = w->json->frames;
    uint32_t depth = 0;
    val_ref v = *top;
    for (;;) {
        if (v.tag == FMT_TAG_LIST || v.tag == FMT_TAG_MAP) {
            base_cursor body = {v.u.s.ptr, v.u.s.ptr + v.u.s.len};
            uint64_t count = 0, bytes = 0;
            if (depth == JSON_INLINE_DEPTH || !base_rd_leb128(&body, &count) || !base_rd_leb128(&body, &bytes) ||
                count > FMT_INLINE_VALUE_MAX)
                return CN_ERR_INTERNAL;
            struct json_frame *f = &frames[depth++];
            *f = (struct json_frame){.p = body.p, .end = body.end, .left = (uint32_t)count, .map = v.tag == FMT_TAG_MAP};
            if (f->map) f->left *= 2;
            CN_TRY(item_open(w, f->map, &f->first));
        } else if (v.tag == FMT_TAG_SET) {
            return io_write_lossy(w, "holds a set, which JSON reads back as a list");
        } else if (depth > 0) {
            CN_TRY(json_scalar(w, &v, true));
        }
        for (;;) {
            if (depth == 0) return CN_OK;
            struct json_frame *f = &frames[depth - 1];
            if (f->left == 0) {
                CN_TRY(io_write_put(w, (const uint8_t *)(f->map ? "}" : "]"), 1));
                depth--;
                continue;
            }
            // A map's key is a string body without its tag.
            const bool key = f->map && f->left % 2 == 0;
            base_cursor cur = {f->p, f->end};
            uint64_t key_len = 0;
            if (key ? !base_rd_leb128(&cur, &key_len) || key_len > base_cursor_remaining(&cur)
                    : !val_decode(&cur, &v))
                return CN_ERR_INTERNAL;
            f->left--;
            if (!key) {
                f->p = cur.p;
                if (!f->map) CN_TRY(item_sep(w, &f->first));
                break;
            }
            CN_TRY(item_sep(w, &f->first));
            const val_ref name = {.tag = FMT_TAG_STRING, .u.s = {cur.p, key_len}};
            f->p = cur.p + key_len;
            CN_TRY(io_write_json_string(w, &name));
            CN_TRY(io_write_put(w, (const uint8_t *)":", 1));
        }
    }
}

/* A large list's or map's key or item longer than an inline value: a string, read in pieces. */
static cn_status long_string(struct io_write_state *w, const struct val_items *items, bool key, const val_ref *v)
{
    CN_TRY(io_write_put(w, (const uint8_t *)"\"", 1));
    for (uint64_t off = 0; off < v->u.s.len;) {
        uint32_t n = 0;
        CN_TRY(val_items_read(items, key, off, w->json->piece, JSON_PIECE, &n));
        if (n == 0) return CN_ERR_INTERNAL;
        CN_TRY(io_write_json_bytes(w, w->json->piece, n));
        off += n;
    }
    return io_write_put(w, (const uint8_t *)"\"", 1);
}

/* A large list or map. Level n reads in slot n % 2; opening level n saves level n - 2, which held that slot. */
static cn_status json_large(struct io_write_state *w, const val_ref *top, uint8_t tag)
{
    struct io_json_write *j = w->json;
    if (tag == FMT_TAG_SET) return io_write_lossy(w, "holds a set, which JSON reads back as a list");
    CN_TRY(val_items_open(&j->items[0], top, w->ctx->run.pool));
    j->level[0] = (struct json_level){.map = tag == FMT_TAG_MAP};
    CN_TRY(item_open(w, j->level[0].map, &j->level[0].first));
    uint64_t depth = 1;
    while (depth > 0) {
        struct val_items *cur = &j->items[(depth - 1) % 2];
        struct json_level *level = &j->level[(depth - 1) % 2];
        val_ref key, v;
        const cn_status status = val_items_next(cur, &key, &v);
        if (status == CN_EOF) {
            CN_TRY(io_write_put(w, (const uint8_t *)(level->map ? "}" : "]"), 1));
            depth--;
            if (depth >= 2) {
                struct json_saved saved;
                CN_TRY(pc_stack_pop(&j->saved, &saved));
                j->level[depth % 2] = saved.level;
                val_items_resume(&j->items[depth % 2], &saved.mark);
            }
            continue;
        }
        CN_TRY(status);
        CN_TRY(item_sep(w, &level->first));
        if (level->map) {
            if (key.tag != FMT_TAG_STRING) return CN_ERR_INTERNAL;
            if (key.u.s.ptr == nullptr) {
                CN_TRY(long_string(w, cur, true, &key));
            } else {
                CN_TRY(io_write_json_string(w, &key));
            }
            CN_TRY(io_write_put(w, (const uint8_t *)":", 1));
        }
        const bool container = v.tag == FMT_TAG_LIST || v.tag == FMT_TAG_MAP || v.tag == FMT_TAG_SET;
        if (container && v.u.s.ptr == nullptr) {
            if (v.tag == FMT_TAG_SET) return io_write_lossy(w, "holds a set, which JSON reads back as a list");
            if (depth >= 2) {
                struct json_saved saved = {.level = j->level[depth % 2]};
                if (!val_items_mark(&j->items[depth % 2], &saved.mark)) return CN_ERR_INTERNAL;
                if (!j->saved_open) {
                    CN_TRY(pc_stack_open(&j->saved, &w->ctx->run, sizeof saved));
                    j->saved_open = true;
                }
                CN_TRY(pc_stack_push(&j->saved, &saved));
            }
            CN_TRY(val_items_open_item(&j->items[depth % 2], cur));
            j->level[depth % 2] = (struct json_level){.map = v.tag == FMT_TAG_MAP};
            CN_TRY(item_open(w, j->level[depth % 2].map, &j->level[depth % 2].first));
            depth++;
        } else if (container) {
            CN_TRY(json_inline(w, &v));
        } else if (v.tag == FMT_TAG_STRING && v.u.s.ptr == nullptr) {
            CN_TRY(long_string(w, cur, false, &v));
        } else {
            CN_TRY(json_scalar(w, &v, true));
        }
    }
    return CN_OK;
}

static cn_status json_value(struct io_write_state *w, const val_ref *v)
{
    if (v->tag == FMT_TAG_LIST || v->tag == FMT_TAG_MAP || v->tag == FMT_TAG_SET) return json_inline(w, v);
    if (v->tag == FMT_TAG_LOB_REF) {
        const uint8_t inner = ((const lob_loc *)(const void *)v->u.raw)->lob.inner_tag;
        if (inner == FMT_TAG_LIST || inner == FMT_TAG_MAP || inner == FMT_TAG_SET) return json_large(w, v, inner);
    }
    return json_scalar(w, v, false);
}

uint32_t io_write_json_tags(void)
{
    static const uint8_t tags[] = {FMT_TAG_TRUE,     FMT_TAG_FALSE, FMT_TAG_INTEGER,        FMT_TAG_FLOAT,
                                   FMT_TAG_STRING,   FMT_TAG_LIST,  FMT_TAG_MAP,            FMT_TAG_DATE,
                                   FMT_TAG_LOCAL_TIME, FMT_TAG_TIME, FMT_TAG_LOCAL_DATETIME, FMT_TAG_DATETIME,
                                   FMT_TAG_DURATION, FMT_TAG_UNBOUND};
    uint32_t mask = 0;
    for (uint32_t i = 0; i < sizeof tags; i++) mask |= 1u << tags[i];
    return mask;
}

cn_status io_write_json_open(struct io_write_state *w)
{
    struct run_ctx *run = &w->ctx->run;
    mem_slab slab;
    CN_TRY(mem_slab_get(run->runtime, run->account, &slab));
    w->json = slab.ptr;
    memset(w->json, 0, offsetof(struct io_json_write, items));
    w->json->slab = slab;
    return w->format == IO_FMT_JSON ? put_cstr(w, "[") : CN_OK;
}

cn_status io_write_json_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    if (w->format == IO_FMT_JSON) CN_TRY(put_cstr(w, w->rows == 0 ? "\n" : ",\n"));
    CN_TRY(put_cstr(w, "{"));
    for (uint32_t col = 0; col < w->n_cols; col++) {
        struct io_column column = {0};
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        val_ref v;
        w->col = col;
        CN_TRY(w->schema->column(w->schema->ctx, col, &column));
        if (col > 0) CN_TRY(put_cstr(w, ","));
        const val_ref name = {.tag = FMT_TAG_STRING, .u.s = column.name};
        CN_TRY(io_write_json_string(w, &name));
        CN_TRY(put_cstr(w, ":"));
        CN_TRY(exec_cell_read(w->ctx, batch, col, row, buf, &v));
        CN_TRY(json_value(w, &v));
    }
    return put_cstr(w, w->format == IO_FMT_JSON ? "}" : "}\n");
}

cn_status io_write_json_finish(struct io_write_state *w)
{
    if (w->format != IO_FMT_JSON) return CN_OK;
    return put_cstr(w, w->rows > 0 ? "\n]\n" : "]\n");
}

void io_write_json_close(struct io_write_state *w)
{
    struct io_json_write *j = w->json;
    if (j == nullptr) return;
    if (j->saved_open) pc_stack_close(&j->saved);
    struct run_ctx *run = &w->ctx->run;
    mem_slab_put(run->runtime, run->account, j->slab);
    w->json = nullptr;
}
