/* cn_bind_text's CN_TYPE_JSON: a JSON list or map (RFC 8259) bound through the statement's value writer. Objects are
 * written with their members in the byte order of their decoded keys, the order maps are stored in, so each object's
 * members are listed and sorted before it is written; a repeated key is refused. Nesting has no limit: the open
 * containers are a linked stack in the statement's memory. */
#include <string.h>

#include "api_cli.h"
#include "api_stmt.h"

/* A member of an object: the offsets of its key's opening quote and of its value. */
struct jentry {
    struct jentry *next;
    uint64_t key, value;
};

struct jframe {
    struct jframe *up;
    struct jentry *entry; /* an object's next member */
    uint64_t pos;         /* an array's next byte; an object's end */
    bool object, first;
};

/* The text is one piece, or a CLI chain from offset base; cur holds the piece last read. */
struct json {
    const struct cli_chain *chain;
    uint64_t base, len;
    const uint8_t *cur;
    uint64_t cur_off, cur_len;
    cn_value_writer writer;
    mem_chunk chunk;
    struct jframe *top, *spare;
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
    while (pos < j->len && (at(j, pos) == ' ' || at(j, pos) == '\t' || at(j, pos) == '\n' || at(j, pos) == '\r'))
        pos++;
    return pos;
}

static cn_status json_alloc(struct json *j, uint32_t size, void **out)
{
    cn_status status = mem_chunk_alloc(&j->chunk, size, 8, out);
    return status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status;
}

/* Strings */

struct jstr {
    struct json *j;
    uint64_t pos; /* the next byte of the string's body */
    uint8_t buf[4];
    uint8_t n, at;
};

static int hex(uint8_t c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static bool hex4(struct json *j, uint64_t pos, uint32_t *out)
{
    *out = 0;
    if (j->len - pos < 4) return false;
    for (int i = 0; i < 4; i++) {
        int d = hex(at(j, pos + (uint64_t)i));
        if (d < 0) return false;
        *out = *out << 4 | (uint32_t)d;
    }
    return true;
}

/* The next byte of the decoded string: CN_OK with *byte, CN_EOF at its closing quote (pos then after it). */
static cn_status jstr_next(struct jstr *s, uint8_t *byte)
{
    if (s->at < s->n) {
        *byte = s->buf[s->at++];
        return CN_OK;
    }
    struct json *j = s->j;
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
    if (cp < 0x80) {
        s->buf[0] = (uint8_t)cp;
        s->n = 1;
    } else if (cp < 0x800) {
        s->buf[0] = (uint8_t)(0xC0 | cp >> 6);
        s->buf[1] = (uint8_t)(0x80 | (cp & 0x3F));
        s->n = 2;
    } else if (cp < 0x10000) {
        s->buf[0] = (uint8_t)(0xE0 | cp >> 12);
        s->buf[1] = (uint8_t)(0x80 | (cp >> 6 & 0x3F));
        s->buf[2] = (uint8_t)(0x80 | (cp & 0x3F));
        s->n = 3;
    } else {
        s->buf[0] = (uint8_t)(0xF0 | cp >> 18);
        s->buf[1] = (uint8_t)(0x80 | (cp >> 12 & 0x3F));
        s->buf[2] = (uint8_t)(0x80 | (cp >> 6 & 0x3F));
        s->buf[3] = (uint8_t)(0x80 | (cp & 0x3F));
        s->n = 4;
    }
    *byte = s->buf[s->at++];
    return CN_OK;
}

/* The string at pos (its opening quote) skipped; *end after its closing quote. */
static cn_status skip_string(struct json *j, uint64_t pos, uint64_t *end)
{
    if (pos >= j->len || at(j, pos) != '"') return CN_ERR_ARGUMENT;
    struct jstr s = {.j = j, .pos = pos + 1};
    uint8_t byte = 0;
    cn_status status;
    while ((status = jstr_next(&s, &byte)) == CN_OK) {}
    if (status != CN_EOF) return status;
    *end = s.pos;
    return CN_OK;
}

/* The decoded string at pos written to the writer in pieces: as a key's bytes, or as a string of unknown length. */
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

/* -1, 0 or 1 as the decoded keys at a and b compare by bytes. */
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

/* Members sorted by key, a top-down merge sort of the list; equal keys are CN_ERR_ARGUMENT. */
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

/* The n bytes at pos as one run: in place inside a piece, else copied into the chunk. A run that cannot be one chunk
 * allocation is a number whose decimal the value writer refuses anyway. */
static cn_status span(struct json *j, uint64_t pos, uint64_t n, const uint8_t **out)
{
    (void)at(j, pos);
    if (pos + n - j->cur_off <= j->cur_len) {
        *out = j->cur + (pos - j->cur_off);
        return CN_OK;
    }
    if (n > MEM_CHUNK_ALLOC_MAX) return CN_ERR_UNSUPPORTED;
    uint8_t *copy = nullptr;
    CN_TRY(json_alloc(j, (uint32_t)n, (void **)&copy));
    for (uint64_t i = 0; i < n; i++) copy[i] = at(j, pos + i);
    *out = copy;
    return CN_OK;
}

/* An integer is int64 when it fits, else a decimal; a fraction or exponent is float64. */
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

/* The end of the value at pos, without writing it: strings and brackets are matched, the rest checked when written. */
static cn_status skip_value(struct json *j, uint64_t pos, uint64_t *end)
{
    uint64_t depth = 0, p = pos;
    do {
        p = ws(j, p);
        if (p >= j->len) return CN_ERR_ARGUMENT;
        const uint8_t c = at(j, p);
        if (c == '"') {
            CN_TRY(skip_string(j, p, &p));
        } else if (c == '[' || c == '{') {
            depth++;
            p++;
        } else if (c == ']' || c == '}') {
            if (depth == 0) return CN_ERR_ARGUMENT;
            depth--;
            p++;
        } else if (depth > 0 && (c == ',' || c == ':')) {
            p++;
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            bool integer = false;
            CN_TRY(skip_number(j, p, &p, &integer));
        } else if (word_at(j, p, "true") || word_at(j, p, "null")) {
            p += 4;
        } else if (word_at(j, p, "false")) {
            p += 5;
        } else {
            return CN_ERR_ARGUMENT;
        }
    } while (depth > 0);
    *end = p;
    return CN_OK;
}

static cn_status push(struct json *j, bool object, uint64_t pos, struct jentry *entry)
{
    struct jframe *frame = j->spare;
    if (frame != nullptr)
        j->spare = frame->up;
    else
        CN_TRY(json_alloc(j, sizeof *frame, (void **)&frame));
    *frame = (struct jframe){.up = j->top, .entry = entry, .pos = pos, .object = object, .first = true};
    j->top = frame;
    return cn_value_writer_begin(j->writer, object ? CN_VE_MAP_BEGIN : CN_VE_LIST_BEGIN);
}

/* An object at pos: its members listed and sorted, then opened. */
static cn_status open_object(struct json *j, uint64_t pos)
{
    struct jentry *list = nullptr, **tail = &list;
    uint64_t p = ws(j, pos + 1);
    if (p < j->len && at(j, p) == '}') return push(j, true, p + 1, nullptr);
    for (;;) {
        struct jentry *entry = nullptr;
        CN_TRY(json_alloc(j, sizeof *entry, (void **)&entry));
        *entry = (struct jentry){.key = p};
        CN_TRY(skip_string(j, p, &p));
        p = ws(j, p);
        if (p >= j->len || at(j, p) != ':') return CN_ERR_ARGUMENT;
        entry->value = ws(j, p + 1);
        CN_TRY(skip_value(j, entry->value, &p));
        *tail = entry;
        tail = &entry->next;
        p = ws(j, p);
        if (p < j->len && at(j, p) == '}') break;
        if (p >= j->len || at(j, p) != ',') return CN_ERR_ARGUMENT;
        p = ws(j, p + 1);
    }
    CN_TRY(sort_members(j, list, &list));
    return push(j, true, p + 1, list);
}

/* The value at pos: a scalar written, *end after it; a container opened, *end 0. */
static cn_status write_value(struct json *j, uint64_t pos, uint64_t *end)
{
    *end = 0;
    if (pos >= j->len) return CN_ERR_ARGUMENT;
    const uint8_t c = at(j, pos);
    if (c == '[') return push(j, false, pos + 1, nullptr);
    if (c == '{') return open_object(j, pos);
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

/* The open container's next step: its end, or its next item. *end is the closed top level's end, else 0. */
static cn_status step(struct json *j, uint64_t *end)
{
    struct jframe *frame = j->top;
    uint64_t next = 0;
    *end = 0;
    if (frame->object) {
        struct jentry *entry = frame->entry;
        if (entry != nullptr) {
            frame->entry = entry->next;
            CN_TRY(write_string(j, entry->key, true));
            return write_value(j, entry->value, &next);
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
            CN_TRY(write_value(j, p, &next));
            if (next != 0) frame->pos = next;
            return CN_OK;
        }
        frame->pos = p + 1;
    }
    // The container ends: an array resumes after its child, which it learns here.
    CN_TRY(cn_value_writer_end(j->writer));
    const uint64_t closed = frame->pos;
    j->top = frame->up;
    frame->up = j->spare;
    j->spare = frame;
    if (j->top == nullptr)
        *end = closed;
    else if (!j->top->object)
        j->top->pos = closed;
    return CN_OK;
}

static cn_status bind_json(cn_stmt handle, const char *name, uint64_t name_len, uint32_t index, struct json *j)
{
    mem_runtime *runtime = nullptr;
    mem_account account = {0};
    CN_TRY(api_stmt_account(handle, &runtime, &account));
    uint64_t start = ws(j, 0), whole = 0;
    if (start >= j->len || (at(j, start) != '[' && at(j, start) != '{')) return CN_ERR_ARGUMENT;
    // Text after the value is refused before anything is bound.
    CN_TRY(skip_value(j, start, &whole));
    if (ws(j, whole) != j->len) return CN_ERR_ARGUMENT;
    cn_status status = mem_chunk_init(runtime, account, &j->chunk);
    while (status == CN_ERR_NO_GRANT && mem_grant_grow(runtime, account, 1))
        status = mem_chunk_init(runtime, account, &j->chunk);
    if (status != CN_OK) return status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status;
    status = index == API_PARAM_BY_NAME ? cn_bind_value_begin(handle, name, name_len, &j->writer)
                                        : cn_cli_bind_value_begin_at(handle, index, &j->writer);
    bool open = status == CN_OK;
    uint64_t end = 0;
    if (status == CN_OK) status = write_value(j, start, &end);
    while (status == CN_OK && end == 0) status = step(j, &end);
    // The last end bound the value and closed the writer.
    if (status == CN_OK) open = false;
    if (open) (void)cn_value_writer_close(j->writer);
    mem_chunk_deinit(&j->chunk);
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
