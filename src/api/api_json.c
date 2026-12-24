/* cn_bind_text's CN_TYPE_JSON: a JSON list or map (RFC 8259) bound via the value writer of the statement. A map is
 * stored in the order of its decoded keys, so the members of an outermost object and of every object inside it are
 * listed in one pass, sorted, and then written; a repeated key is rejected. There is no limit on the nesting level: the
 * open containers are a linked list in an account of the bind, and what is written is used again. All of it runs in one
 * worker task, in steps of one token. */
#include <string.h>

#include "api_cli.h"
#include "api_stmt.h"

/* What the parser allocates; each starts with the link that also chains it once it is free. */
enum : uint32_t { JSON_FRAME, JSON_SCAN, JSON_OBJECT, JSON_ENTRY, JSON_KINDS };
enum : uint32_t { CANCEL_BYTES = 65536 };

struct jlink {
    struct jlink *next;
};

/* A member: the offsets of its key's opening quote and of its value, and the outermost objects in that value. */
struct jentry {
    struct jentry *next;
    struct jobject *objects;
    uint64_t key, value;
};

/* An object not written yet: its members by key, and the offset after it; next follows it in the same member. */
struct jobject {
    struct jobject *next;
    struct jentry *entries;
    uint64_t end;
};

/* An object whose members are being listed; arrays counts the open arrays of the member's value. */
struct jscan {
    struct jscan *up;
    struct jobject *object, **objects;
    struct jentry **entries;
    uint64_t arrays;
    bool valued;
};

struct jframe {
    struct jframe *up;
    struct jentry *entry;    /* an object's next member */
    struct jobject *objects; /* an array's listed objects not reached yet */
    uint64_t pos;            /* an array's next byte; an object's end */
    bool object, first;
};

/* The text is one piece, or a CLI chain from offset base. cur holds the piece last read. */
struct json {
    const struct cli_chain *chain;
    uint64_t base, len;
    const uint8_t *cur;
    uint64_t cur_off, cur_len;
    cn_value_writer writer;
    mem_runtime *runtime;
    mem_chunk chunk;
    const _Atomic uint32_t *cancel;
    uint32_t bytes_read; /* of strings, to read cancel now and then */
    bool begun;
    struct jscan *scan; /* the object being listed, up to scan_pos, inside the outermost one listed */
    uint64_t scan_pos;
    struct jobject *listed;
    struct jframe *top;
    struct jlink *spare[JSON_KINDS];
};

/* The byte at pos, which is below len. */
static uint8_t at(struct json *j, uint64_t pos)
{
    if (pos - j->cur_off >= j->cur_len) {
        j->cur_len = cli_chain_at(j->chain, j->base + pos, &j->cur);
        if (j->cur_len > j->len - pos) j->cur_len = j->len - pos;
        j->cur_off = pos;
    }
    return j->cur[pos - j->cur_off];
}

static uint64_t ws(struct json *j, uint64_t pos)
{
    while (pos < j->len && (at(j, pos) == ' ' || at(j, pos) == '\t' || at(j, pos) == '\n' || at(j, pos) == '\r')) pos++;
    return pos;
}

/* Strings */

struct jstr {
    struct json *j;
    uint64_t pos; /* the next byte of the string's body */
    uint8_t buf[4];
    uint8_t n, at;
};

static bool hex4(struct json *j, uint64_t pos, uint32_t *out)
{
    *out = 0;
    if (j->len - pos < 4) return false;
    for (int i = 0; i < 4; i++) {
        int d = base_hex_digit(at(j, pos + (uint64_t)i));
        if (d < 0) return false;
        *out = *out << 4 | (uint32_t)d;
    }
    return true;
}

/* The next byte of the decoded string: CN_OK with *byte, or CN_EOF at its closing quote, with pos then after it. */
static cn_status jstr_next(struct jstr *s, uint8_t *byte)
{
    if (s->at < s->n) {
        *byte = s->buf[s->at++];
        return CN_OK;
    }
    struct json *j = s->j;
    if (++j->bytes_read % CANCEL_BYTES == 0 && atomic_load_explicit(j->cancel, memory_order_acquire) != 0)
        return CN_ERR_CANCELLED;
    if (s->pos >= j->len) return CN_ERR_ARGUMENT;
    uint8_t c = at(j, s->pos++);
    if (c == '"') return CN_EOF;
    if (c < 0x20) return CN_ERR_ARGUMENT;
    if (c != '\\') {
        *byte = c;
        return CN_OK;
    }
    if (s->pos >= j->len) return CN_ERR_ARGUMENT;
    c = at(j, s->pos++);
    static const char simple[] = "\"\\/bfnrt", value[] = "\"\\/\b\f\n\r\t";
    const char *escape = c == 'u' ? nullptr : memchr(simple, c, sizeof simple - 1);
    if (escape != nullptr) {
        *byte = (uint8_t)value[escape - simple];
        return CN_OK;
    }
    uint32_t cp = 0;
    if (c != 'u' || !hex4(j, s->pos, &cp)) return CN_ERR_ARGUMENT;
    s->pos += 4;
    if (cp >= 0xDC00 && cp <= 0xDFFF) return CN_ERR_ARGUMENT;
    if (cp >= 0xD800 && cp <= 0xDBFF) {
        uint32_t low = 0;
        if (j->len - s->pos < 6 || at(j, s->pos) != '\\' || at(j, s->pos + 1) != 'u' || !hex4(j, s->pos + 2, &low) ||
            low < 0xDC00 || low > 0xDFFF)
            return CN_ERR_ARGUMENT;
        s->pos += 6;
        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
    }
    s->at = 0;
    s->n = (uint8_t)base_utf8_put(cp, s->buf);
    *byte = s->buf[s->at++];
    return CN_OK;
}

/* Skips the string at pos (its opening quote). *end is after its closing quote. */
static cn_status skip_string(struct json *j, uint64_t pos, uint64_t *end)
{
    if (pos >= j->len || at(j, pos) != '"') return CN_ERR_ARGUMENT;
    struct jstr s = {.j = j, .pos = pos + 1};
    uint8_t byte = 0;
    cn_status status;
    while ((status = jstr_next(&s, &byte)) == CN_OK) {
    }
    if (status != CN_EOF) return status;
    *end = s.pos;
    return CN_OK;
}

/* Writes the decoded string at pos to the writer in pieces: as the bytes of a key, or as a string of unknown length. */
static cn_status write_string(struct json *j, uint64_t pos, bool key)
{
    uint8_t piece[2048];
    uint32_t n = 0;
    struct jstr s = {.j = j, .pos = pos + 1};
    uint8_t byte = 0;
    cn_status status;
    if (!key) {
        cn_value open = {.type = CN_TYPE_STRING, .flags = CN_VALUE_LARGE};
        open.u.bytes.len = UINT64_MAX;
        CN_TRY(cn_value_writer_scalar(j->writer, &open));
    } else {
        CN_TRY(cn_value_writer_begin(j->writer, CN_VE_MAP_KEY));
    }
    while ((status = jstr_next(&s, &byte)) == CN_OK) {
        piece[n++] = byte;
        if (n == sizeof piece) {
            CN_TRY(cn_value_writer_bytes(j->writer, piece, n));
            n = 0;
        }
    }
    if (status != CN_EOF) return status;
    if (n > 0) CN_TRY(cn_value_writer_bytes(j->writer, piece, n));
    return cn_value_writer_end(j->writer);
}

/* Gives -1, 0 or 1 as the decoded keys at a and b compare by bytes. */
static cn_status key_compare(struct json *j, uint64_t a, uint64_t b, int *order)
{
    struct jstr x = {.j = j, .pos = a + 1}, y = {.j = j, .pos = b + 1};
    for (;;) {
        uint8_t bx = 0, by = 0;
        cn_status sx = jstr_next(&x, &bx), sy = jstr_next(&y, &by);
        if (sx != CN_OK && sx != CN_EOF) return sx;
        if (sy != CN_OK && sy != CN_EOF) return sy;
        if (sx == CN_EOF || sy == CN_EOF) {
            *order = sx == sy ? 0 : sx == CN_EOF ? -1 : 1;
            return CN_OK;
        }
        if (bx != by) {
            *order = bx < by ? -1 : 1;
            return CN_OK;
        }
    }
}

/* Sorts the members by key, with a top-down merge sort of the list. Equal keys are CN_ERR_ARGUMENT. */
static cn_status sort_members(struct json *j, struct jentry *list, struct jentry **out)
{
    if (list == nullptr || list->next == nullptr) {
        *out = list;
        return CN_OK;
    }
    struct jentry *slow = list, *fast = list->next;
    while (fast != nullptr && fast->next != nullptr) {
        slow = slow->next;
        fast = fast->next->next;
    }
    struct jentry *right = slow->next, *left = list;
    slow->next = nullptr;
    CN_TRY(sort_members(j, left, &left));
    CN_TRY(sort_members(j, right, &right));
    struct jentry head = {0}, *tail = &head;
    while (left != nullptr && right != nullptr) {
        int order = 0;
        CN_TRY(key_compare(j, left->key, right->key, &order));
        if (order == 0) return CN_ERR_ARGUMENT;
        struct jentry **take = order < 0 ? &left : &right;
        tail->next = *take;
        tail = *take;
        *take = (*take)->next;
    }
    tail->next = left != nullptr ? left : right;
    *out = head.next;
    return CN_OK;
}

/* Numbers and literals */

static bool digit_at(struct json *j, uint64_t pos)
{
    return pos < j->len && at(j, pos) >= '0' && at(j, pos) <= '9';
}

static cn_status skip_number(struct json *j, uint64_t pos, uint64_t *end, bool *integer)
{
    uint64_t p = pos;
    *integer = true;
    if (p < j->len && at(j, p) == '-') p++;
    if (!digit_at(j, p)) return CN_ERR_ARGUMENT;
    if (at(j, p) == '0')
        p++;
    else
        while (digit_at(j, p)) p++;
    if (p < j->len && at(j, p) == '.') {
        *integer = false;
        if (!digit_at(j, ++p)) return CN_ERR_ARGUMENT;
        while (digit_at(j, p)) p++;
    }
    if (p < j->len && (at(j, p) == 'e' || at(j, p) == 'E')) {
        *integer = false;
        if (++p < j->len && (at(j, p) == '+' || at(j, p) == '-')) p++;
        if (!digit_at(j, p)) return CN_ERR_ARGUMENT;
        while (digit_at(j, p)) p++;
    }
    *end = p;
    return CN_OK;
}

static bool word_at(struct json *j, uint64_t pos, const char *word)
{
    size_t n = strlen(word);
    if (j->len - pos < n) return false;
    for (size_t i = 0; i < n; i++)
        if (at(j, pos + i) != (uint8_t)word[i]) return false;
    return true;
}

/* The n bytes at pos as one run: in place inside a piece, else copied into the chunk. A run that does not fit in one
 * chunk allocation is a number whose decimal the value writer refuses anyway. */
static cn_status span(struct json *j, uint64_t pos, uint64_t n, const uint8_t **out)
{
    (void)at(j, pos);
    if (pos + n - j->cur_off <= j->cur_len) {
        *out = j->cur + (pos - j->cur_off);
        return CN_OK;
    }
    if (n > MEM_CHUNK_ALLOC_MAX) return CN_ERR_UNSUPPORTED;
    uint8_t *copy = nullptr;
    CN_TRY(api_chunk_alloc(j->runtime, &j->chunk, (uint32_t)n, (void **)&copy));
    for (uint64_t i = 0; i < n; i++) copy[i] = at(j, pos + i);
    *out = copy;
    return CN_OK;
}

/* An integer is int64 when it fits, else a decimal. A number with a fraction or exponent is float64. */
static cn_status write_number(struct json *j, uint64_t pos, uint64_t end, bool integer)
{
    cn_value value = {.type = CN_TYPE_INT64};
    const bool negative = at(j, pos) == '-';
    if (integer) {
        uint64_t magnitude = 0;
        bool fits = true;
        for (uint64_t p = pos + (negative ? 1 : 0); p < end; p++) {
            const uint8_t digit = (uint8_t)(at(j, p) - '0');
            if (magnitude > (UINT64_MAX - digit) / 10) fits = false;
            magnitude = fits ? magnitude * 10 + digit : magnitude;
        }
        if (fits && magnitude <= (uint64_t)INT64_MAX + (negative ? 1 : 0)) {
            value.u.i64 = negative ? (int64_t)(0 - magnitude) : (int64_t)magnitude;
            return cn_value_writer_scalar(j->writer, &value);
        }
        const uint64_t first = pos + (negative ? 1 : 0);
        const uint8_t *digits = nullptr;
        CN_TRY(span(j, first, end - first, &digits));
        value = (cn_value){.type = CN_TYPE_DECIMAL};
        value.u.decimal.digits = (const char *)digits;
        value.u.decimal.digits_len = end - first;
        value.u.decimal.negative = negative;
        return cn_value_writer_scalar(j->writer, &value);
    }
    cn_slice slice = {nullptr, end - pos};
    CN_TRY(span(j, pos, end - pos, &slice.ptr));
    const struct base_src src = base_src_slice(&slice);
    value.type = CN_TYPE_FLOAT64;
    CN_TRY(val_float_parse(&src, &value.u.f64));
    return cn_value_writer_scalar(j->writer, &value);
}

/* Containers */

/* *end is after the scalar at pos, which is not written. */
static cn_status skip_scalar(struct json *j, uint64_t pos, uint64_t *end)
{
    bool integer = false;
    if (at(j, pos) == '"') return skip_string(j, pos, end);
    if (word_at(j, pos, "true") || word_at(j, pos, "null"))
        *end = pos + 4;
    else if (word_at(j, pos, "false"))
        *end = pos + 5;
    else
        return skip_number(j, pos, end, &integer);
    return CN_OK;
}

static cn_status take(struct json *j, uint32_t kind, uint32_t bytes, void **out)
{
    struct jlink *link = j->spare[kind];
    if (link == nullptr) return api_chunk_alloc(j->runtime, &j->chunk, bytes, out);
    j->spare[kind] = link->next;
    memset(link, 0, bytes);
    *out = link;
    return CN_OK;
}

static void give(struct json *j, uint32_t kind, void *used)
{
    struct jlink *link = used;
    link->next = j->spare[kind];
    j->spare[kind] = link;
}

static cn_status push(struct json *j, bool object, uint64_t pos, struct jentry *entry, struct jobject *objects)
{
    struct jframe *frame = nullptr;
    CN_TRY(take(j, JSON_FRAME, sizeof *frame, (void **)&frame));
    *frame =
        (struct jframe){.up = j->top, .entry = entry, .objects = objects, .pos = pos, .object = object, .first = true};
    j->top = frame;
    return cn_value_writer_begin(j->writer, object ? CN_VE_MAP_BEGIN : CN_VE_LIST_BEGIN);
}

/* An object is listed at *out, inside the one being listed if any. */
static cn_status scan_open(struct json *j, struct jobject **out)
{
    struct jobject *object = nullptr;
    struct jscan *scan = nullptr;
    CN_TRY(take(j, JSON_OBJECT, sizeof *object, (void **)&object));
    CN_TRY(take(j, JSON_SCAN, sizeof *scan, (void **)&scan));
    *out = object;
    *scan = (struct jscan){.up = j->scan, .object = object, .entries = &object->entries};
    j->scan = scan;
    return CN_OK;
}

/* The member whose key is at pos; *value is where its value starts. */
static cn_status scan_key(struct json *j, struct jscan *scan, uint64_t pos, uint64_t *value)
{
    struct jentry *entry = nullptr;
    CN_TRY(take(j, JSON_ENTRY, sizeof *entry, (void **)&entry));
    entry->key = pos;
    CN_TRY(skip_string(j, pos, &pos));
    pos = ws(j, pos);
    if (pos >= j->len || at(j, pos) != ':') return CN_ERR_ARGUMENT;
    *value = entry->value = ws(j, pos + 1);
    *scan->entries = entry;
    scan->entries = &entry->next;
    scan->objects = &entry->objects;
    scan->valued = false;
    return CN_OK;
}

/* The next token of the outermost object being listed; its members and those of every object inside it are sorted, and
 * scan is null after its end. What an array holds besides objects is checked when it is written. */
static cn_status scan_step(struct json *j)
{
    struct jscan *scan = j->scan;
    const uint64_t p = ws(j, j->scan_pos);
    if (p >= j->len) return CN_ERR_ARGUMENT;
    const uint8_t c = at(j, p);
    const bool item = scan->arrays > 0;
    const bool empty = scan->object->entries == nullptr;
    j->scan_pos = p + 1;
    if (c == '}' && !item && (empty || scan->valued)) {
        CN_TRY(sort_members(j, scan->object->entries, &scan->object->entries));
        scan->object->end = p + 1;
        j->scan = scan->up;
        give(j, JSON_SCAN, scan);
        if (j->scan != nullptr) j->scan->valued = j->scan->arrays == 0;
    } else if (empty) {
        return scan_key(j, scan, p, &j->scan_pos);
    } else if (c == ',' && !item && scan->valued) {
        return scan_key(j, scan, ws(j, p + 1), &j->scan_pos);
    } else if (item && (c == ',' || c == ']')) {
        if (c == ']') scan->valued = --scan->arrays == 0;
    } else if (scan->valued) {
        return CN_ERR_ARGUMENT;
    } else if (c == '[') {
        scan->arrays++;
    } else if (c == '{') {
        struct jobject **at_end = scan->objects;
        CN_TRY(scan_open(j, at_end));
        scan->objects = &(*at_end)->next;
    } else {
        CN_TRY(skip_scalar(j, p, &j->scan_pos));
        scan->valued = !item;
    }
    return CN_OK;
}

static cn_status object_open(struct json *j, struct jobject *object)
{
    const cn_status status = push(j, true, object->end, object->entries, nullptr);
    give(j, JSON_OBJECT, object);
    return status;
}

/* pos is a value, so a scalar is written and *end after it, or a container is opened and *end 0. *objects are the
 * listed objects not reached yet; an outermost object is listed first and then opened by the next steps. */
static cn_status write_value(struct json *j, uint64_t pos, struct jobject **objects, uint64_t *end)
{
    *end = 0;
    if (pos >= j->len) return CN_ERR_ARGUMENT;
    const uint8_t c = at(j, pos);
    if (c == '[') return push(j, false, pos + 1, nullptr, *objects);
    if (c == '{') {
        struct jobject *object = *objects;
        if (object == nullptr) {
            j->scan_pos = pos + 1;
            return scan_open(j, &j->listed);
        }
        *objects = object->next;
        return object_open(j, object);
    }
    if (c == '"') {
        CN_TRY(skip_string(j, pos, end));
        return write_string(j, pos, false);
    }
    cn_value value = {.type = CN_TYPE_NULL};
    if (word_at(j, pos, "true") || word_at(j, pos, "false")) {
        value.type = CN_TYPE_BOOL;
        value.u.boolean = c == 't';
        *end = pos + (c == 't' ? 4 : 5);
        return cn_value_writer_scalar(j->writer, &value);
    }
    if (word_at(j, pos, "null")) {
        *end = pos + 4;
        return cn_value_writer_scalar(j->writer, &value);
    }
    bool integer = false;
    CN_TRY(skip_number(j, pos, end, &integer));
    return write_number(j, pos, *end, integer);
}

/* The next token of the object being listed, or the next step of the open container: its end, or the next item. *end is
 * the end of the closed top level, else 0. */
static cn_status step(struct json *j, uint64_t *end)
{
    struct jframe *frame = j->top;
    uint64_t next = 0;
    *end = 0;
    if (j->scan != nullptr) {
        CN_TRY(scan_step(j));
        return j->scan != nullptr ? CN_OK : object_open(j, j->listed);
    }
    if (frame->object) {
        struct jentry *entry = frame->entry;
        if (entry != nullptr) {
            struct jentry member = *entry;
            frame->entry = member.next;
            give(j, JSON_ENTRY, entry);
            CN_TRY(write_string(j, member.key, true));
            return write_value(j, member.value, &member.objects, &next);
        }
    } else {
        uint64_t p = ws(j, frame->pos);
        const bool closes = p < j->len && at(j, p) == ']';
        if (!closes) {
            if (!frame->first) {
                if (p >= j->len || at(j, p) != ',') return CN_ERR_ARGUMENT;
                p = ws(j, p + 1);
            }
            frame->first = false;
            CN_TRY(write_value(j, p, &frame->objects, &next));
            if (next != 0) frame->pos = next;
            return CN_OK;
        }
        frame->pos = p + 1;
    }
    // The container ends. An array resumes after its child, whose end it learns here.
    CN_TRY(cn_value_writer_end(j->writer));
    j->top = frame->up;
    if (j->top == nullptr) {
        *end = frame->pos;
    } else if (!j->top->object) {
        j->top->pos = frame->pos;
        if (!frame->object) j->top->objects = frame->objects;
    }
    give(j, JSON_FRAME, frame);
    return CN_OK;
}

static cn_status json_step(void *ctx, const _Atomic uint32_t *cancel, bool *done)
{
    struct json *j = ctx;
    uint64_t end = 0;
    if (j->begun) {
        CN_TRY(step(j, &end));
    } else {
        const uint64_t start = ws(j, 0);
        if (start >= j->len || (at(j, start) != '[' && at(j, start) != '{')) return CN_ERR_ARGUMENT;
        j->cancel = cancel;
        j->begun = true;
        struct jobject *none = nullptr;
        CN_TRY(write_value(j, start, &none, &end));
    }
    *done = end != 0;
    return *done && ws(j, end) != j->len ? CN_ERR_ARGUMENT : CN_OK;
}

static cn_status bind_json(cn_stmt handle, const char *name, uint64_t name_len, uint32_t index, struct json *j)
{
    struct api_call call;
    CN_TRY(api_call_open(&call, handle.v, CN_KIND_STMT, nullptr));
    struct api_stmt *stmt = call.object;
    j->runtime = call.runtime->mem;
    j->writer.v = API_FN_WRITER;
    // The statement's grant stays whole for the value writer.
    mem_account account = {0};
    cn_status status = api_account_open(call.runtime, stmt->engine->busy_timeout_ms, stmt->conn, 1, 1, &account);
    if (status == CN_ERR_NO_GRANT) status = CN_ERR_MEMORY_LIMIT;
    if (status == CN_OK) {
        status = mem_chunk_init(j->runtime, account, &j->chunk);
        if (status == CN_OK) status = api_param_build(call.runtime, stmt, name, name_len, index, json_step, j);
        mem_chunk_deinit(&j->chunk);
        mem_account_close(j->runtime, account);
    }
    api_call_close(&call);
    return status;
}

cn_status api_bind_json(cn_stmt handle, const char *name, uint64_t name_len, uint32_t index, const uint8_t *text,
                        uint64_t len)
{
    struct json j = {.len = len, .cur = text, .cur_len = len};
    return bind_json(handle, name, name_len, index, &j);
}

cn_status cn_cli_bind_json_at(cn_stmt handle, uint32_t index, const struct cli_chain *chain, uint64_t offset,
                              uint64_t len)
{
    struct json j = {.chain = chain, .base = offset, .len = len};
    return bind_json(handle, nullptr, 0, index, &j);
}
