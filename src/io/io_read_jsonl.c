/* JSON Lines on the framing of the CSV reader: a line is one object, its keys name the columns, and each value keeps
 * its own JSON type unless its column declares one. Keys are found through an index by name hash. The index is rebuilt
 * from the columns at each call, so it needs no room in a parked reader. */
#include "io_json.h"

#include <string.h>

enum : uint32_t { CHUNK = 256, NAME_MAX = 8192, SLOTS_MIN = 16 };

struct cell {
    uint64_t stamp;
    uint64_t pos;
};

static struct io_jsonl *jl_of(struct io_reader_state *reader)
{
    return io_csv_jsonl(reader);
}

/* The hash (FNV-1a) and length of a name, fed in pieces. */
struct hash {
    uint32_t h;
    uint64_t len;
};

static void hash_bytes(struct hash *hash, cn_slice piece)
{
    for (uint64_t i = 0; i < piece.len; i++) hash->h = (hash->h ^ piece.ptr[i]) * 16777619u;
    hash->len += piece.len;
}

static cn_status hash_piece(void *ctx, cn_slice piece)
{
    hash_bytes(ctx, piece);
    return CN_OK;
}

static cn_status col_hash(struct io_reader_state *reader, uint32_t col, uint32_t *h)
{
    uint64_t begin = 0;
    uint32_t len = 0;
    uint8_t buf[CHUNK];
    struct hash hash = {.h = 2166136261u};
    CN_TRY(io_csv_col_span(reader, col, &begin, &len));
    for (uint32_t done = 0; done < len;) {
        const uint32_t n = len - done < CHUNK ? len - done : CHUNK;
        CN_TRY(io_csv_names_read(reader, begin + done, n, buf));
        hash_bytes(&hash, (cn_slice){buf, n});
        done += n;
    }
    *h = hash.h;
    return CN_OK;
}

static cn_status key_hash(struct io_nt_line *line, uint64_t key, struct hash *hash)
{
    uint8_t buf[CHUNK];
    *hash = (struct hash){.h = 2166136261u};
    return io_json_string(line, key, buf, CHUNK, hash_piece, hash, nullptr);
}

/* Compares a key with a column's name, piece by piece; CN_EOF stops the decoding at the first difference. */
struct compare {
    struct io_reader_state *reader;
    uint64_t begin;
    uint32_t len;
    uint32_t done;
};

static cn_status compare_piece(void *ctx, cn_slice piece)
{
    struct compare *cmp = ctx;
    uint8_t name[CHUNK];
    if (piece.len > cmp->len - cmp->done) return CN_EOF;
    CN_TRY(io_csv_names_read(cmp->reader, cmp->begin + cmp->done, (uint32_t)piece.len, name));
    if (memcmp(name, piece.ptr, piece.len) != 0) return CN_EOF;
    cmp->done += (uint32_t)piece.len;
    return CN_OK;
}

static cn_status key_is(struct io_reader_state *reader, struct io_nt_line *line, uint64_t key, uint32_t col, bool *eq)
{
    uint8_t buf[CHUNK];
    struct compare cmp = {.reader = reader};
    CN_TRY(io_csv_col_span(reader, col, &cmp.begin, &cmp.len));
    cn_status status = io_json_string(line, key, buf, CHUNK, compare_piece, &cmp, nullptr);
    if (status != CN_OK && status != CN_EOF) return status;
    *eq = status == CN_OK && cmp.done == cmp.len;
    return CN_OK;
}

static cn_status slot_put(struct io_jsonl *jl, uint32_t h, uint32_t col)
{
    const uint32_t mask = jl->n_slots - 1;
    for (uint32_t i = h & mask;; i = (i + 1) & mask) {
        uint32_t slot = 0;
        CN_TRY(pc_array_get(&jl->slots, i, &slot));
        if (slot != 0) continue;
        slot = col + 1;
        return pc_array_set(&jl->slots, i, &slot);
    }
}

/* Builds the index, sized to be at most half full with n columns, from the first n_cols columns. */
static cn_status index_build(struct io_reader_state *reader, uint32_t n)
{
    struct io_jsonl *jl = jl_of(reader);
    uint32_t n_slots = SLOTS_MIN;
    while (n_slots < 2 * (uint64_t)n) n_slots *= 2;
    if (jl->slots_open) pc_array_close(&jl->slots);
    jl->slots_open = false;
    CN_TRY(pc_array_open(&jl->slots, &reader->ctx->run, sizeof(uint32_t), PC_HINT_GROW));
    jl->slots_open = true;
    jl->n_slots = n_slots;
    for (uint32_t col = 0; col < io_csv_n_cols(reader); col++) {
        uint32_t h = 0;
        CN_TRY(col_hash(reader, col, &h));
        CN_TRY(slot_put(jl, h, col));
    }
    return CN_OK;
}

/* The column that a key names, or UINT32_MAX when there is none; *hash is set when the index was probed (hash->len is 0
 * otherwise). */
static cn_status find(struct io_reader_state *reader, struct io_nt_line *line, uint64_t key, uint32_t *col,
                      struct hash *hash)
{
    struct io_jsonl *jl = jl_of(reader);
    bool eq = false;
    *hash = (struct hash){0};
    if (jl->hint < io_csv_n_cols(reader)) {
        CN_TRY(key_is(reader, line, key, jl->hint, &eq));
        if (eq) {
            *col = jl->hint++;
            return CN_OK;
        }
    }
    CN_TRY(key_hash(line, key, hash));
    const uint32_t mask = jl->n_slots - 1;
    for (uint32_t i = hash->h & mask;; i = (i + 1) & mask) {
        uint32_t slot = 0;
        CN_TRY(pc_array_get(&jl->slots, i, &slot));
        if (slot == 0) break;
        CN_TRY(key_is(reader, line, key, slot - 1, &eq));
        if (!eq) continue;
        *col = slot - 1;
        jl->hint = slot;
        return CN_OK;
    }
    *col = UINT32_MAX;
    return CN_OK;
}

cn_status io_jsonl_open(struct io_reader_state *reader)
{
    struct io_jsonl *jl = jl_of(reader);
    *jl = (struct io_jsonl){0};
    cn_status status = io_json_work_open(&jl->json, &reader->ctx->run);
    if (status == CN_OK) status = pc_array_open(&jl->cells, &reader->ctx->run, sizeof(struct cell), PC_HINT_GROW);
    jl->cells_open = status == CN_OK;
    if (status == CN_OK) status = index_build(reader, io_csv_n_cols(reader));
    if (status != CN_OK) io_jsonl_close(reader);
    return status;
}

void io_jsonl_close(struct io_reader_state *reader)
{
    struct io_jsonl *jl = jl_of(reader);
    io_json_work_close(&jl->json);
    if (jl->slots_open) pc_array_close(&jl->slots);
    if (jl->cells_open) pc_array_close(&jl->cells);
    *jl = (struct io_jsonl){0};
}

/* The one object of a line: *pos is its '{', and *empty is set for a blank line; CN_ERR_IMPORT_CORRUPT with *at and
 * *reason. */
static cn_status object_of(struct io_jsonl *jl, struct io_nt_line *line, uint64_t *pos, bool *empty, uint64_t *at,
                           const char **reason)
{
    const uint64_t start = io_json_ws(line, 0);
    *empty = start >= line->len;
    if (*empty) return CN_OK;
    uint64_t end = 0;
    uint8_t kind = 0;
    CN_TRY(io_json_check(line, &jl->json, start, &end, &kind, at, reason));
    if (io_json_ws(line, end) < line->len) {
        *at = io_json_ws(line, end);
        *reason = "text after the JSON value";
        return CN_ERR_IMPORT_CORRUPT;
    }
    if (kind != IO_JSON_OBJECT) {
        *at = start;
        *reason = "a line that is not a JSON object";
        return CN_ERR_IMPORT_CORRUPT;
    }
    *pos = start;
    return CN_OK;
}

/* Sampling: each key that is not a column yet becomes one. */
struct sample_walk {
    struct io_reader_state *reader;
    struct io_nt_line *line;
    const char *reason;
    uint64_t at;
};

static cn_status name_piece(void *ctx, cn_slice piece)
{
    return io_csv_names_add(ctx, piece.ptr, (uint32_t)piece.len);
}

static cn_status sample_member(void *ctx, uint64_t key, uint64_t, uint64_t)
{
    struct sample_walk *walk = ctx;
    struct io_reader_state *reader = walk->reader;
    struct io_jsonl *jl = jl_of(reader);
    uint32_t col = 0;
    struct hash hash = {0};
    // A key that was not found was hashed by the probe.
    CN_TRY(find(reader, walk->line, key, &col, &hash));
    if (col != UINT32_MAX) return CN_OK;
    const uint32_t n = io_csv_n_cols(reader);
    walk->at = key;
    if (n >= EXEC_SCHEMA_COLS_MAX - 1) walk->reason = "more than 65,534 columns";
    if (hash.len > NAME_MAX) walk->reason = "column name longer than 8192 bytes";
    if (walk->reason != nullptr) return CN_ERR_IMPORT_LIMIT;
    uint8_t buf[CHUNK];
    CN_TRY(io_json_string(walk->line, key, buf, CHUNK, name_piece, reader, nullptr));
    CN_TRY(io_csv_col_push(reader));
    jl->hint = n + 1;
    if (2 * ((uint64_t)n + 1) > jl->n_slots) return index_build(reader, n + 1);
    return slot_put(jl, hash.h, n);
}

cn_status io_jsonl_sample(struct io_reader_state *reader, struct io_nt_line *line, bool *sampled, uint64_t *at,
                          const char **reason)
{
    struct io_jsonl *jl = jl_of(reader);
    uint64_t pos = 0;
    bool empty = false;
    *sampled = false;
    jl->hint = 0;
    cn_status status = object_of(jl, line, &pos, &empty, at, reason);
    // A line that is not an object fails in the rows pass, with its row number.
    if (status == CN_ERR_IMPORT_CORRUPT || empty) return CN_OK;
    CN_TRY(status);
    struct sample_walk walk = {.reader = reader, .line = line};
    status = io_json_members(line, &jl->json, pos, sample_member, &walk);
    if (walk.reason != nullptr) {
        *at = walk.at;
        *reason = walk.reason;
    }
    *sampled = status == CN_OK;
    return status;
}

/* Rows */

static uint8_t kind_at(struct io_nt_line *line, uint64_t pos)
{
    switch (io_nt_at(line, pos)) {
    case 'n': return IO_JSON_NULL;
    case 't': return IO_JSON_TRUE;
    case 'f': return IO_JSON_FALSE;
    case '"': return IO_JSON_STRING;
    case '[': return IO_JSON_ARRAY;
    case '{': return IO_JSON_OBJECT;
    default: return IO_JSON_NUMBER;
    }
}

static bool temporal(uint8_t tag)
{
    return tag == FMT_TAG_DATE || tag == FMT_TAG_LOCAL_TIME || tag == FMT_TAG_TIME || tag == FMT_TAG_LOCAL_DATETIME ||
           tag == FMT_TAG_DATETIME || tag == FMT_TAG_DURATION;
}

struct gather {
    uint8_t *buf;
    uint64_t n;
};

static cn_status gather_piece(void *ctx, cn_slice piece)
{
    struct gather *g = ctx;
    if (piece.len > FMT_INLINE_VALUE_MAX - g->n) return CN_EOF;
    memcpy(g->buf + g->n, piece.ptr, piece.len);
    g->n += piece.len;
    return CN_OK;
}

/* Decodes a string's text into scratch for a temporal column; *fits is false when it is longer than an inline value. */
static cn_status short_text(struct io_reader_state *reader, struct io_nt_line *line, uint64_t pos, cn_slice *text,
                            bool *fits)
{
    uint8_t buf[CHUNK];
    struct gather g = {.buf = io_csv_scratch(reader)};
    cn_status status = io_json_string(line, pos, buf, CHUNK, gather_piece, &g, nullptr);
    if (status != CN_OK && status != CN_EOF) return status;
    *fits = status == CN_OK;
    *text = (cn_slice){g.buf, g.n};
    return CN_OK;
}

/* The value at pos for a column of type tag (0 for any): *value, or *fit false when it does not fit. A built value
 * leaves builder open. */
static cn_status cell_value(struct io_reader_state *reader, struct io_nt_line *line, uint64_t pos, uint8_t tag,
                            struct val_builder *builder, bool *built, val_ref *value, bool *fit)
{
    const uint8_t kind = kind_at(line, pos);
    *fit = true;
    *built = false;
    if (kind == IO_JSON_NULL) {
        *value = (val_ref){.tag = FMT_TAG_NULL};
        return CN_OK;
    }
    if (tag == FMT_TAG_FLOAT) {
        *value = (val_ref){.tag = FMT_TAG_FLOAT};
        *fit = false;
        if (kind != IO_JSON_NUMBER) return CN_OK;
        cn_status status = io_json_float(line, pos, &value->u.f);
        *fit = status == CN_OK;
        return status == CN_ERR_IMPORT_CORRUPT ? CN_OK : status;
    }
    if (temporal(tag)) {
        cn_slice text = {nullptr, 0};
        if (kind == IO_JSON_STRING) CN_TRY(short_text(reader, line, pos, &text, fit));
        *fit = *fit && kind == IO_JSON_STRING && io_text_cast(tag, text, value) == CN_OK;
        return CN_OK;
    }
    *fit = tag == 0 || (tag == FMT_TAG_STRING && kind == IO_JSON_STRING) ||
           (tag == FMT_TAG_TRUE && (kind == IO_JSON_TRUE || kind == IO_JSON_FALSE)) ||
           (tag == FMT_TAG_INTEGER && kind == IO_JSON_NUMBER);
    if (!*fit) return CN_OK;
    CN_TRY(io_json_value(&reader->ctx->run, line, &jl_of(reader)->json, pos, io_csv_scratch(reader), builder, built,
                         value));
    *fit = tag != FMT_TAG_INTEGER || value->tag == FMT_TAG_INTEGER;
    return CN_OK;
}

/* Closes a built value that was not handed to a batch: a temp large value is dropped with its builder. */
static void built_close(struct io_reader_state *reader, struct val_builder *builder, bool built, const val_ref *value)
{
    if (!built) return;
    if (value->tag == FMT_TAG_LOB_REF) lob_drop_temp(&reader->ctx->run, (const lob_loc *)(const void *)value->u.raw);
    val_builder_close(builder);
}

struct check_walk {
    struct io_reader_state *reader;
    struct io_nt_line *line;
    const char *reason;
    uint64_t at;
    uint32_t column;
};

static cn_status check_member(void *ctx, uint64_t key, uint64_t value_pos, uint64_t)
{
    struct check_walk *walk = ctx;
    struct io_reader_state *reader = walk->reader;
    struct io_jsonl *jl = jl_of(reader);
    uint32_t col = 0;
    struct hash hash = {0};
    CN_TRY(find(reader, walk->line, key, &col, &hash));
    if (col == UINT32_MAX) {
        walk->at = key;
        walk->reason = "a key that is not a column";
        return CN_ERR_IMPORT_CORRUPT;
    }
    uint8_t tag = 0;
    CN_TRY(io_csv_col_tag(reader, col, &tag));
    // A value of any type is checked by the line's check; a declared type is tried here.
    if (tag != 0 && kind_at(walk->line, value_pos) != IO_JSON_NULL) {
        struct val_builder builder = {0};
        bool built = false, fit = false;
        val_ref value = {0};
        cn_status status = cell_value(reader, walk->line, value_pos, tag, &builder, &built, &value, &fit);
        built_close(reader, &builder, built, &value);
        CN_TRY(status);
        if (!fit) {
            walk->at = value_pos;
            walk->column = col + 1;
            walk->reason = io_type_reason(tag);
            return CN_ERR_IMPORT_CORRUPT;
        }
    }
    const struct cell cell = {.stamp = jl->stamp, .pos = value_pos};
    return pc_array_set(&jl->cells, col, &cell);
}

cn_status io_jsonl_check(struct io_reader_state *reader, struct io_nt_line *line, uint32_t *column, uint64_t *at,
                         const char **reason, bool *empty)
{
    struct io_jsonl *jl = jl_of(reader);
    uint64_t pos = 0;
    *column = 0;
    *reason = nullptr;
    jl->stamp++;
    jl->hint = 0;
    CN_TRY(object_of(jl, line, &pos, empty, at, reason));
    if (*empty) return CN_OK;
    struct check_walk walk = {.reader = reader, .line = line};
    cn_status status = io_json_members(line, &jl->json, pos, check_member, &walk);
    if (walk.reason != nullptr) {
        *at = walk.at;
        *column = walk.column;
        *reason = walk.reason;
    }
    return status;
}

cn_status io_jsonl_set(struct io_reader_state *reader, struct exec_batch *out, struct io_nt_line *line)
{
    struct io_jsonl *jl = jl_of(reader);
    const uint32_t n = io_csv_n_cols(reader);
    for (uint32_t col = 0; col < n; col++) {
        struct cell cell = {0};
        CN_TRY(pc_array_get(&jl->cells, col, &cell));
        if (cell.stamp != jl->stamp) continue;
        uint8_t tag = 0;
        CN_TRY(io_csv_col_tag(reader, col, &tag));
        struct val_builder builder = {0};
        bool built = false, fit = false;
        val_ref value = {0};
        cn_status status = cell_value(reader, line, cell.pos, tag, &builder, &built, &value, &fit);
        if (status == CN_OK && !fit) status = CN_ERR_INTERNAL; /* the check passed it */
        if (status != CN_OK) {
            built_close(reader, &builder, built, &value);
            return status;
        }
        // io_set_value takes over a temp large value, even when it fails.
        if (value.tag != FMT_TAG_NULL) status = io_set_value(reader, out, col + 1, &value);
        if (built) val_builder_close(&builder);
        CN_TRY(status);
    }
    return CN_OK;
}
