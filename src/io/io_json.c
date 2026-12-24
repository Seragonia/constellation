/* JSON values read from a line (RFC 8259, strict). Each value is checked whole by a scan; a container is then measured
 * by a second scan and written into a value builder by a third walk. Every walk keeps its open containers on the work
 * arrays and loops, so nesting has no limit. */
#include "io_json.h"

#include <string.h>

enum : uint32_t { JSON_CHUNK = 256 };

/* The first failure of a check: the offending byte and the reason. */
struct jerr {
    uint64_t pos;
    const char *reason;
};

/* An open container. base is where its members start on the members array; count is the number of its items or members,
 * and body their encoded bytes (measured); pos and next walk it when writing. */
struct jframe {
    uint64_t start;
    uint64_t ordinal;
    uint64_t base;
    uint64_t count;
    uint64_t body;
    uint64_t pos;
    uint64_t next;
    bool object;
    bool first;
};

/* A container's encoding: where it ends, its item count and its body length. */
struct jsize {
    uint64_t start;
    uint64_t end;
    uint64_t count;
    uint64_t body;
};

/* A member of an object: its key's opening quote, its value's first byte and the key's decoded length. */
struct jmember {
    uint64_t key;
    uint64_t value;
    uint64_t key_len;
};

/* One walk over a text. f is the innermost open container, and the ones around it are on the frames array; members is
 * the length in use of the members array, and ordinal is the number of containers opened so far. */
struct jscan {
    struct io_nt_line *line;
    struct io_json_work *w;
    struct jerr *e;
    struct jframe f;
    uint64_t open;
    uint64_t members;
    uint64_t ordinal;
    uint64_t n_sizes;
    bool sizes;
};

enum { S_VALUE, S_KEY, S_AFTER };

enum num_kind { NUM_INTEGER, NUM_DECIMAL, NUM_FLOAT };

/* Bytes and characters */

static bool is_ws(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static bool is_digit(int c)
{
    return c >= '0' && c <= '9';
}

static uint64_t skip_ws(struct io_nt_line *line, uint64_t pos)
{
    while (is_ws(io_nt_at(line, pos))) pos++;
    return pos;
}

/* The byte at pos in *c, or -1 past the end. A read error is returned as itself. */
static cn_status peek(struct io_nt_line *line, uint64_t pos, int *c)
{
    *c = io_nt_at(line, pos);
    return *c < 0 && line->status != CN_OK ? line->status : CN_OK;
}

static cn_status bad(struct jerr *e, uint64_t pos, const char *reason)
{
    e->pos = pos;
    e->reason = reason;
    return CN_ERR_IMPORT_CORRUPT;
}

static uint8_t kind_of(int c)
{
    switch (c) {
    case 'n': return IO_JSON_NULL;
    case 'f': return IO_JSON_FALSE;
    case 't': return IO_JSON_TRUE;
    case '"': return IO_JSON_STRING;
    case '[': return IO_JSON_ARRAY;
    case '{': return IO_JSON_OBJECT;
    default: return is_digit(c) || c == '-' ? IO_JSON_NUMBER : 0;
    }
}

/* Strings */

static cn_status scan_hex4(struct io_nt_line *line, uint64_t pos, uint32_t *value, struct jerr *e)
{
    *value = 0;
    for (uint64_t i = 0; i < 4; i++) {
        int c = 0;
        CN_TRY(peek(line, pos + i, &c));
        const int d = base_hex_digit(c);
        if (d < 0) return bad(e, pos + i, "bad \\u escape");
        *value = *value << 4 | (uint32_t)d;
    }
    return CN_OK;
}

/* The escape whose backslash is at p: its code point goes to *cp (surrogate pairs joined), and the position after it to
 * *next. */
static cn_status scan_escape(struct io_nt_line *line, uint64_t p, uint64_t *next, uint32_t *cp, struct jerr *e)
{
    static const char simple[] = "\"\\/bfnrt", value[] = "\"\\/\b\f\n\r\t";
    int c = 0;
    CN_TRY(peek(line, p + 1, &c));
    if (c < 0) return bad(e, p + 1, "string not closed");
    if (c != 'u') {
        const void *hit = memchr(simple, c, sizeof simple - 1);
        if (hit == nullptr) return bad(e, p + 1, "bad escape");
        *cp = (uint8_t)value[(const char *)hit - simple];
        *next = p + 2;
        return CN_OK;
    }
    uint32_t unit = 0;
    CN_TRY(scan_hex4(line, p + 2, &unit, e));
    if (unit >= 0xDC00 && unit <= 0xDFFF) return bad(e, p, "lone surrogate");
    *cp = unit;
    *next = p + 6;
    if (unit >= 0xD800 && unit <= 0xDBFF) {
        int b0 = 0, b1 = 0;
        CN_TRY(peek(line, p + 6, &b0));
        CN_TRY(peek(line, p + 7, &b1));
        if (b0 != '\\' || b1 != 'u') return bad(e, p, "lone surrogate");
        uint32_t low = 0;
        CN_TRY(scan_hex4(line, p + 8, &low, e));
        if (low < 0xDC00 || low > 0xDFFF) return bad(e, p, "lone surrogate");
        *cp = 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00);
        *next = p + 12;
    }
    return CN_OK;
}

/* Checks the string whose opening quote is at pos; *end is after its closing quote. */
static cn_status scan_string(struct io_nt_line *line, uint64_t pos, uint64_t *end, struct jerr *e)
{
    uint64_t p = pos + 1;
    for (;;) {
        int c = 0;
        CN_TRY(peek(line, p, &c));
        if (c < 0) return bad(e, p, "string not closed");
        if (c == '"') {
            *end = p + 1;
            return CN_OK;
        }
        if (c < 0x20) return bad(e, p, "control character in a string");
        if (c == '\\') {
            uint64_t next = 0;
            uint32_t cp = 0;
            CN_TRY(scan_escape(line, p, &next, &cp, e));
            p = next;
        } else if (c < 0x80) {
            p++;
        } else {
            uint32_t cp = 0, len = 0;
            if (!io_nt_char(line, p, &cp, &len)) {
                if (line->status != CN_OK) return line->status;
                return bad(e, p, "invalid UTF-8");
            }
            p += len;
        }
    }
}

/* A string's decoded bytes, one at a time, from the body after the opening quote; buf holds the bytes of a code point
 * that are not given yet. */
struct jstr {
    struct io_nt_line *line;
    uint64_t pos;
    uint8_t buf[4];
    uint8_t n;
    uint8_t at;
};

/* The next decoded byte: CN_OK with *byte, or CN_EOF after the closing quote. The text was already checked, so anything
 * else in it is an internal error. */
static cn_status jstr_next(struct jstr *s, uint8_t *byte)
{
    if (s->at < s->n) {
        *byte = s->buf[s->at++];
        return CN_OK;
    }
    struct io_nt_line *line = s->line;
    int c = 0;
    CN_TRY(peek(line, s->pos, &c));
    if (c < 0) return CN_ERR_INTERNAL;
    if (c == '"') {
        s->pos++;
        return CN_EOF;
    }
    if (c != '\\') {
        s->pos++;
        *byte = (uint8_t)c;
        return CN_OK;
    }
    struct jerr ignored = {0};
    uint64_t next = 0;
    uint32_t cp = 0;
    CN_TRY(scan_escape(line, s->pos, &next, &cp, &ignored));
    s->pos = next;
    s->n = (uint8_t)base_utf8_put(cp, s->buf);
    s->at = 1;
    *byte = s->buf[0];
    return CN_OK;
}

cn_status io_json_string(struct io_nt_line *line, uint64_t pos, uint8_t *buf, uint32_t cap, io_piece_fn *piece,
                         void *ctx, uint64_t *len)
{
    if (cap == 0) return CN_ERR_ARGUMENT;
    struct jstr s = {.line = line, .pos = pos + 1};
    uint32_t have = 0;
    uint64_t total = 0;
    uint8_t byte = 0;
    cn_status status;
    while ((status = jstr_next(&s, &byte)) == CN_OK) {
        buf[have++] = byte;
        total++;
        if (have == cap) {
            CN_TRY(piece(ctx, (cn_slice){buf, have}));
            have = 0;
        }
    }
    if (status != CN_EOF) return status;
    if (have > 0) CN_TRY(piece(ctx, (cn_slice){buf, have}));
    if (len != nullptr) *len = total;
    return CN_OK;
}

/* The decoded length of the checked string whose opening quote is at pos. */
static cn_status string_len(struct io_nt_line *line, uint64_t pos, uint64_t *len)
{
    struct jstr s = {.line = line, .pos = pos + 1};
    uint64_t n = 0;
    uint8_t byte = 0;
    cn_status status;
    while ((status = jstr_next(&s, &byte)) == CN_OK) n++;
    if (status != CN_EOF) return status;
    *len = n;
    return CN_OK;
}

/* -1, 0 or 1 as the decoded keys at a and b compare by bytes; a prefix sorts first. */
static cn_status key_order(struct io_nt_line *line, uint64_t a, uint64_t b, int *order)
{
    struct jstr x = {.line = line, .pos = a + 1}, y = {.line = line, .pos = b + 1};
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

/* Numbers, literals and scalars */

static cn_status scan_digits(struct io_nt_line *line, uint64_t *p, int *c)
{
    while (is_digit(*c)) {
        (*p)++;
        CN_TRY(peek(line, *p, c));
    }
    return CN_OK;
}

/* Checks the number at pos; *end is after it. */
static cn_status scan_number(struct io_nt_line *line, uint64_t pos, uint64_t *end, struct jerr *e)
{
    uint64_t p = pos;
    int c = 0;
    CN_TRY(peek(line, p, &c));
    if (c == '-') {
        p++;
        CN_TRY(peek(line, p, &c));
    }
    if (!is_digit(c)) return bad(e, p, "digit expected in a number");
    if (c == '0') {
        p++;
        CN_TRY(peek(line, p, &c));
        if (is_digit(c)) return bad(e, p, "leading zero in a number");
    } else {
        CN_TRY(scan_digits(line, &p, &c));
    }
    if (c == '.') {
        p++;
        CN_TRY(peek(line, p, &c));
        if (!is_digit(c)) return bad(e, p, "digit expected after the point");
        CN_TRY(scan_digits(line, &p, &c));
    }
    if (c == 'e' || c == 'E') {
        p++;
        CN_TRY(peek(line, p, &c));
        if (c == '+' || c == '-') {
            p++;
            CN_TRY(peek(line, p, &c));
        }
        if (!is_digit(c)) return bad(e, p, "digit expected in the exponent");
        CN_TRY(scan_digits(line, &p, &c));
    }
    *end = p;
    return CN_OK;
}

static cn_status scan_word(struct io_nt_line *line, uint64_t pos, const char *word, uint64_t *end, struct jerr *e)
{
    for (uint64_t i = 0; word[i] != '\0'; i++) {
        int c = 0;
        CN_TRY(peek(line, pos + i, &c));
        if (c != (unsigned char)word[i]) return bad(e, pos + i, "not a JSON value");
    }
    *end = pos + strlen(word);
    return CN_OK;
}

static bool real_text(struct io_nt_line *line, uint64_t pos, uint64_t end);
static cn_status float_of(struct io_nt_line *line, uint64_t pos, uint64_t end, double *out);

/* Checks the null, true, false, string or number at pos; *end is after it. A float past the double range is refused
 * here, so a checked value always converts. */
static cn_status scan_scalar(struct io_nt_line *line, uint64_t pos, uint64_t *end, struct jerr *e)
{
    int c = 0;
    CN_TRY(peek(line, pos, &c));
    if (c == '"') return scan_string(line, pos, end, e);
    if (c == 'n') return scan_word(line, pos, "null", end, e);
    if (c == 't') return scan_word(line, pos, "true", end, e);
    if (c == 'f') return scan_word(line, pos, "false", end, e);
    if (c != '-' && !is_digit(c)) return bad(e, pos, "not a JSON value");
    CN_TRY(scan_number(line, pos, end, e));
    if (!real_text(line, pos, *end)) return CN_OK;
    double unused = 0;
    cn_status status = float_of(line, pos, *end, &unused);
    return status == CN_ERR_ARGUMENT ? bad(e, pos, "number out of range") : status;
}

/* Whether the number text [pos, end) has a fraction or an exponent. */
static bool real_text(struct io_nt_line *line, uint64_t pos, uint64_t end)
{
    for (uint64_t p = pos; p < end; p++) {
        const int c = io_nt_at(line, p);
        if (c == '.' || c == 'e' || c == 'E') return true;
    }
    return false;
}

/* For number text without a fraction or exponent: whether it fits int64, and its value when it does. */
static bool int64_text(struct io_nt_line *line, uint64_t pos, uint64_t end, int64_t *value)
{
    const bool negative = io_nt_at(line, pos) == '-';
    uint64_t magnitude = 0;
    for (uint64_t p = negative ? pos + 1 : pos; p < end; p++) {
        const int c = io_nt_at(line, p);
        if (!is_digit(c)) return false;
        const uint64_t digit = (uint64_t)(c - '0');
        if (magnitude > (UINT64_MAX - digit) / 10) return false;
        magnitude = magnitude * 10 + digit;
    }
    if (magnitude > (uint64_t)INT64_MAX + (negative ? 1u : 0u)) return false;
    if (!negative)
        *value = (int64_t)magnitude;
    else
        *value = magnitude == 0 ? 0 : -(int64_t)(magnitude - 1) - 1;
    return true;
}

static enum num_kind classify(struct io_nt_line *line, uint64_t pos, uint64_t end, int64_t *value)
{
    if (real_text(line, pos, end)) return NUM_FLOAT;
    return int64_text(line, pos, end, value) ? NUM_INTEGER : NUM_DECIMAL;
}

/* A number's text as a source for the val parsers; it is read by offset from the line, and nothing is copied. */
struct text {
    struct io_nt_line *line;
    uint64_t pos;
};

static cn_status text_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct text *t = src->ctx;
    const uint64_t left = src->len - off;
    const uint32_t take = left < cap ? (uint32_t)left : cap;
    for (uint32_t i = 0; i < take; i++) {
        const int c = io_nt_at(t->line, t->pos + off + i);
        if (c < 0) return t->line->status != CN_OK ? t->line->status : CN_ERR_INTERNAL;
        dst[i] = (uint8_t)c;
    }
    *n = take;
    return CN_OK;
}

static struct base_src text_src(struct text *t, struct io_nt_line *line, uint64_t pos, uint64_t end)
{
    *t = (struct text){.line = line, .pos = pos};
    return (struct base_src){.len = end - pos, .read_at = text_read, .ctx = t};
}

/* CN_ERR_ARGUMENT past the double range. */
static cn_status float_of(struct io_nt_line *line, uint64_t pos, uint64_t end, double *out)
{
    struct text t = {0};
    struct base_src src = text_src(&t, line, pos, end);
    return val_float_parse(&src, out);
}

cn_status io_json_float(struct io_nt_line *line, uint64_t pos, double *out)
{
    struct jerr e = {0};
    uint64_t end = 0;
    CN_TRY(scan_number(line, pos, &end, &e));
    cn_status status = float_of(line, pos, end, out);
    return status == CN_ERR_ARGUMENT ? CN_ERR_IMPORT_CORRUPT : status;
}

struct count_sink {
    struct val_sink sink;
    uint64_t n;
};

static cn_status count_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    (void)bytes;
    ((struct count_sink *)sink)->n += n;
    return CN_OK;
}

/* Writes a decimal's encoding into a value builder without its first skip bytes (the tag, for a top-level value). */
struct put_sink {
    struct val_sink sink;
    struct val_builder *builder;
    uint32_t skip;
};

static cn_status put_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct put_sink *put = (struct put_sink *)sink;
    const uint32_t drop = put->skip < n ? put->skip : n;
    put->skip -= drop;
    return n > drop ? val_builder_append(put->builder, (cn_slice){bytes + drop, n - drop}) : CN_OK;
}

/* Writes a top-level decimal's encoding into scratch, which holds IO_JSON_SCRATCH bytes. */
struct scratch_sink {
    struct val_sink sink;
    uint8_t *buf;
    uint32_t n;
};

static cn_status scratch_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct scratch_sink *s = (struct scratch_sink *)sink;
    if (n > IO_JSON_SCRATCH - s->n) return CN_ERR_IMPORT_LIMIT;
    memcpy(s->buf + s->n, bytes, n);
    s->n += n;
    return CN_OK;
}

/* The bytes of a number's encoding, tag included: 9 for an integer or a float, and the decimal's size otherwise. */
static cn_status number_size(struct io_nt_line *line, uint64_t pos, uint64_t end, uint64_t *size, struct jerr *e)
{
    int64_t value = 0;
    if (classify(line, pos, end, &value) != NUM_DECIMAL) {
        *size = 9;
        return CN_OK;
    }
    struct text t = {0};
    struct base_src src = text_src(&t, line, pos, end);
    struct count_sink count = {.sink = {.write = count_write}};
    cn_status status = val_dec_parse(&src, &count.sink);
    if (status == CN_ERR_ARGUMENT) return bad(e, pos, "number out of range");
    CN_TRY(status);
    *size = count.n;
    return CN_OK;
}

/* The encoded size of the scalar in [pos, end), as a list item or a map value. */
static cn_status scalar_size(struct io_nt_line *line, uint64_t pos, uint64_t end, uint64_t *size, struct jerr *e)
{
    const int c = io_nt_at(line, pos);
    if (c == '"') {
        uint64_t len = 0;
        CN_TRY(string_len(line, pos, &len));
        *size = 1 + base_leb128_size(len) + len;
        return CN_OK;
    }
    if (c == '-' || is_digit(c)) return number_size(line, pos, end, size, e);
    *size = 1;
    return CN_OK;
}

/* Members: heap sort by key, then the repeat check */

static cn_status member_order(struct io_nt_line *line, struct io_json_work *w, uint64_t i, uint64_t j, int *order)
{
    struct jmember a = {0}, b = {0};
    CN_TRY(pc_array_get(&w->members, i, &a));
    CN_TRY(pc_array_get(&w->members, j, &b));
    return key_order(line, a.key, b.key, order);
}

static cn_status swap_members(struct io_json_work *w, uint64_t i, uint64_t j)
{
    struct jmember a = {0}, b = {0};
    CN_TRY(pc_array_get(&w->members, i, &a));
    CN_TRY(pc_array_get(&w->members, j, &b));
    CN_TRY(pc_array_set(&w->members, i, &b));
    return pc_array_set(&w->members, j, &a);
}

/* Restores the max-heap property below root, in the heap of the first n members from base. */
static cn_status sift(struct io_nt_line *line, struct io_json_work *w, uint64_t base, uint64_t n, uint64_t root)
{
    for (;;) {
        uint64_t child = 2 * root + 1;
        if (child >= n) return CN_OK;
        int order = 0;
        if (child + 1 < n) {
            CN_TRY(member_order(line, w, base + child, base + child + 1, &order));
            if (order < 0) child++;
        }
        CN_TRY(member_order(line, w, base + root, base + child, &order));
        if (order >= 0) return CN_OK;
        CN_TRY(swap_members(w, base + root, base + child));
        root = child;
    }
}

/* Sorts the members [base, base + n) by key; *dup is the position of a key equal to an earlier one, UINT64_MAX if none.
 */
static cn_status sort_members(struct io_nt_line *line, struct io_json_work *w, uint64_t base, uint64_t n, uint64_t *dup)
{
    *dup = UINT64_MAX;
    for (uint64_t i = n / 2; i > 0; i--) CN_TRY(sift(line, w, base, n, i - 1));
    for (uint64_t last = n; last > 1; last--) {
        CN_TRY(swap_members(w, base, base + last - 1));
        CN_TRY(sift(line, w, base, last - 1, 0));
    }
    for (uint64_t i = 1; i < n; i++) {
        struct jmember a = {0}, b = {0};
        int order = 0;
        CN_TRY(pc_array_get(&w->members, base + i - 1, &a));
        CN_TRY(pc_array_get(&w->members, base + i, &b));
        CN_TRY(key_order(line, a.key, b.key, &order));
        if (order == 0) {
            *dup = a.key > b.key ? a.key : b.key;
            return CN_OK;
        }
    }
    return CN_OK;
}

/* The walk: checks a value and, with sizes, measures every container. Of the open containers, f is the innermost, and
 * the ones around it are saved on the frames array. */

static cn_status push(struct jscan *s, bool object, uint64_t start, uint64_t base)
{
    if (s->open > 0) CN_TRY(pc_array_set(&s->w->frames, s->open - 1, &s->f));
    s->f = (struct jframe){.start = start, .ordinal = s->ordinal++, .base = base, .object = object, .first = true};
    s->open++;
    return CN_OK;
}

/* A value was completed inside the innermost container: its encoded size is added to the body, and an item is
 * counted. */
static void complete(struct jscan *s, uint64_t size)
{
    if (s->open == 0) return;
    if (s->sizes) s->f.body += size;
    if (!s->f.object) s->f.count++;
}

/* Closes the innermost container, which ends at end, and completes it in the one around it. */
static cn_status pop(struct jscan *s, uint64_t end)
{
    const struct jframe f = s->f;
    uint64_t size = 0;
    if (s->sizes) {
        size = 1 + base_leb128_size(f.count) + base_leb128_size(f.body) + f.body;
        const struct jsize rec = {.start = f.start, .end = end, .count = f.count, .body = f.body};
        CN_TRY(pc_array_set(&s->w->sizes, f.ordinal, &rec));
    }
    if (f.object) {
        uint64_t dup = UINT64_MAX;
        CN_TRY(sort_members(s->line, s->w, f.base, s->members - f.base, &dup));
        if (dup != UINT64_MAX) return bad(s->e, dup, "repeated key");
    }
    s->members = f.base;
    s->open--;
    if (s->open > 0) CN_TRY(pc_array_get(&s->w->frames, s->open - 1, &s->f));
    complete(s, size);
    return CN_OK;
}

/* Scans the value at pos: checked, *end after it. */
static cn_status scan(struct jscan *s, uint64_t pos, uint64_t *end)
{
    struct io_nt_line *line = s->line;
    uint64_t p = pos;
    uint8_t state = S_VALUE;
    for (;;) {
        int c = 0;
        if (state == S_VALUE) {
            CN_TRY(io_cancelled(s->w->ctx));
            CN_TRY(peek(line, p, &c));
            if (c == '[' || c == '{') {
                const bool object = c == '{';
                CN_TRY(push(s, object, p, s->members));
                p = skip_ws(line, p + 1);
                CN_TRY(peek(line, p, &c));
                if (c == (object ? '}' : ']')) {
                    p++;
                    CN_TRY(pop(s, p));
                    state = S_AFTER;
                } else {
                    state = object ? S_KEY : S_VALUE;
                }
                continue;
            }
            uint64_t next = 0, size = 0;
            CN_TRY(scan_scalar(line, p, &next, s->e));
            if (s->sizes) CN_TRY(scalar_size(line, p, next, &size, s->e));
            complete(s, size);
            p = next;
            state = S_AFTER;
        } else if (state == S_KEY) {
            CN_TRY(peek(line, p, &c));
            if (c != '"') return bad(s->e, p, "object key expected");
            uint64_t key_end = 0;
            CN_TRY(scan_string(line, p, &key_end, s->e));
            const struct jmember m = {.key = p};
            CN_TRY(pc_array_set(&s->w->members, s->members, &m));
            s->members++;
            if (s->sizes) {
                uint64_t len = 0;
                CN_TRY(string_len(line, p, &len));
                s->f.body += base_leb128_size(len) + len;
            }
            s->f.count++;
            p = skip_ws(line, key_end);
            CN_TRY(peek(line, p, &c));
            if (c != ':') return bad(s->e, p, "':' expected after an object key");
            p = skip_ws(line, p + 1);
            state = S_VALUE;
        } else {
            if (s->open == 0) {
                *end = p;
                return CN_OK;
            }
            p = skip_ws(line, p);
            CN_TRY(peek(line, p, &c));
            if (s->f.object) {
                if (c == ',') {
                    p = skip_ws(line, p + 1);
                    state = S_KEY;
                    continue;
                }
                if (c != '}') return bad(s->e, p, "',' or '}' expected");
            } else {
                if (c == ',') {
                    p = skip_ws(line, p + 1);
                    state = S_VALUE;
                    continue;
                }
                if (c != ']') return bad(s->e, p, "',' or ']' expected");
            }
            p++;
            CN_TRY(pop(s, p));
        }
    }
}

/* The write walk: the sizes of the measured containers, found by their start, and the members of an object in key
 * order.
 */

/* The size record of the container that starts at start; the sizes are in start order, one per container. */
static cn_status find_size(struct io_json_work *w, uint64_t n, uint64_t start, struct jsize *out)
{
    uint64_t lo = 0, hi = n;
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        struct jsize rec = {0};
        CN_TRY(pc_array_get(&w->sizes, mid, &rec));
        if (rec.start == start) {
            *out = rec;
            return CN_OK;
        }
        if (rec.start < start)
            lo = mid + 1;
        else
            hi = mid;
    }
    return CN_ERR_INTERNAL;
}

/* The position just after the value at p: from its size for a container, and from its scan for a scalar. */
static cn_status value_end(struct jscan *s, uint64_t p, uint64_t *end)
{
    int c = 0;
    CN_TRY(peek(s->line, p, &c));
    if (c == '[' || c == '{') {
        struct jsize rec = {0};
        CN_TRY(find_size(s->w, s->n_sizes, p, &rec));
        *end = rec.end;
        return CN_OK;
    }
    return scan_scalar(s->line, p, end, s->e);
}

/* Puts the members of the object at start onto the members array from s->members, sorted by key; *count is their
 * number. */
static cn_status collect_members(struct jscan *s, uint64_t start, uint64_t *count)
{
    struct io_nt_line *line = s->line;
    const uint64_t base = s->members;
    uint64_t p = skip_ws(line, start + 1);
    int c = 0;
    CN_TRY(peek(line, p, &c));
    *count = 0;
    while (c != '}') {
        struct jmember m = {.key = p};
        uint64_t key_end = 0, vend = 0;
        CN_TRY(scan_string(line, p, &key_end, s->e));
        CN_TRY(string_len(line, p, &m.key_len));
        m.value = skip_ws(line, skip_ws(line, key_end) + 1);
        CN_TRY(value_end(s, m.value, &vend));
        CN_TRY(pc_array_set(&s->w->members, s->members, &m));
        s->members++;
        (*count)++;
        p = skip_ws(line, vend);
        CN_TRY(peek(line, p, &c));
        if (c == '}') break;
        p = skip_ws(line, p + 1);
        CN_TRY(peek(line, p, &c));
    }
    uint64_t dup = UINT64_MAX;
    return sort_members(line, s->w, base, *count, &dup);
}

/* Builder output: every append is part of the value's encoding. */

static cn_status put(struct val_builder *b, const uint8_t *bytes, uint32_t n)
{
    return val_builder_append(b, (cn_slice){bytes, n});
}

static cn_status put_byte(struct val_builder *b, uint8_t value)
{
    return put(b, &value, 1);
}

static cn_status put_leb(struct val_builder *b, uint64_t value)
{
    uint8_t buf[10];
    base_wcursor cur = {buf, buf + sizeof buf};
    if (!base_wr_leb128(&cur, value)) return CN_ERR_INTERNAL;
    return put(b, buf, (uint32_t)(cur.p - buf));
}

static cn_status put_piece(void *ctx, cn_slice piece)
{
    return val_builder_append(ctx, piece);
}

/* Writes the number text [pos, end) as a scalar list item or map value, tag included. */
static cn_status write_number(struct io_nt_line *line, struct val_builder *b, uint64_t pos, uint64_t end)
{
    int64_t value = 0;
    struct text t = {0};
    struct base_src src = text_src(&t, line, pos, end);
    switch (classify(line, pos, end, &value)) {
    case NUM_INTEGER: {
        uint8_t bytes[9];
        bytes[0] = (uint8_t)FMT_TAG_INTEGER;
        base_wcursor cur = {bytes + 1, bytes + sizeof bytes};
        if (!base_wr_u64le(&cur, (uint64_t)value)) return CN_ERR_INTERNAL;
        return put(b, bytes, sizeof bytes);
    }
    case NUM_FLOAT: {
        double d = 0;
        CN_TRY(float_of(line, pos, end, &d));
        uint8_t bytes[9];
        bytes[0] = (uint8_t)FMT_TAG_FLOAT;
        memcpy(bytes + 1, &d, sizeof d);
        return put(b, bytes, sizeof bytes);
    }
    default: {
        struct put_sink sink = {.sink = {.write = put_write}, .builder = b};
        return val_dec_parse(&src, &sink.sink);
    }
    }
}

static cn_status write_scalar(struct jscan *s, struct val_builder *b, uint64_t p)
{
    struct io_nt_line *line = s->line;
    int c = 0;
    uint64_t end = 0;
    CN_TRY(peek(line, p, &c));
    CN_TRY(scan_scalar(line, p, &end, s->e));
    if (c == '"') {
        uint64_t len = 0;
        uint8_t chunk[JSON_CHUNK];
        CN_TRY(string_len(line, p, &len));
        CN_TRY(put_byte(b, (uint8_t)FMT_TAG_STRING));
        CN_TRY(put_leb(b, len));
        return io_json_string(line, p, chunk, JSON_CHUNK, put_piece, b, nullptr);
    }
    if (c == 'n') return put_byte(b, (uint8_t)FMT_TAG_NULL);
    if (c == 't') return put_byte(b, (uint8_t)FMT_TAG_TRUE);
    if (c == 'f') return put_byte(b, (uint8_t)FMT_TAG_FALSE);
    return write_number(line, b, p, end);
}

/* Opens the container at start: writes its tag (none for the top one, whose builder has it), its count and its body
 * length, then pushes the frame; an object first collects its members. */
static cn_status enter(struct jscan *s, struct val_builder *b, uint64_t start, uint8_t tag)
{
    struct jsize rec = {0};
    CN_TRY(find_size(s->w, s->n_sizes, start, &rec));
    if (tag != 0) CN_TRY(put_byte(b, tag));
    CN_TRY(put_leb(b, rec.count));
    CN_TRY(put_leb(b, rec.body));
    const bool object = io_nt_at(s->line, start) == '{';
    const uint64_t base = s->members;
    uint64_t count = 0;
    if (object) CN_TRY(collect_members(s, start, &count));
    CN_TRY(push(s, object, start, base));
    s->f.count = count;
    s->f.pos = skip_ws(s->line, start + 1);
    return CN_OK;
}

/* Closes the innermost container and resumes the one around it. */
static cn_status leave(struct jscan *s)
{
    s->members = s->f.base;
    s->open--;
    if (s->open > 0) return pc_array_get(&s->w->frames, s->open - 1, &s->f);
    return CN_OK;
}

/* The item or member value at p: a scalar is written whole, and a container is opened. */
static cn_status emit(struct jscan *s, struct val_builder *b, uint64_t p)
{
    int c = 0;
    CN_TRY(peek(s->line, p, &c));
    if (c == '[') return enter(s, b, p, (uint8_t)FMT_TAG_LIST);
    if (c == '{') return enter(s, b, p, (uint8_t)FMT_TAG_MAP);
    return write_scalar(s, b, p);
}

/* Writes the whole container at top, whose builder is open. */
static cn_status write_tree(struct jscan *s, struct val_builder *b, uint64_t top)
{
    struct io_nt_line *line = s->line;
    uint8_t chunk[JSON_CHUNK];
    CN_TRY(enter(s, b, top, 0));
    while (s->open > 0) {
        if (s->f.object) {
            if (s->f.next == s->f.count) {
                CN_TRY(leave(s));
                continue;
            }
            struct jmember m = {0};
            CN_TRY(pc_array_get(&s->w->members, s->f.base + s->f.next, &m));
            s->f.next++;
            CN_TRY(put_leb(b, m.key_len));
            CN_TRY(io_json_string(line, m.key, chunk, JSON_CHUNK, put_piece, b, nullptr));
            CN_TRY(emit(s, b, m.value));
            continue;
        }
        int c = 0;
        CN_TRY(peek(line, s->f.pos, &c));
        if (c == ']') {
            CN_TRY(leave(s));
            continue;
        }
        uint64_t p = s->f.pos, end = 0;
        if (!s->f.first) p = skip_ws(line, p + 1);
        s->f.first = false;
        CN_TRY(value_end(s, p, &end));
        s->f.pos = skip_ws(line, end);
        CN_TRY(emit(s, b, p));
    }
    return CN_OK;
}

/* The public functions */

cn_status io_json_work_open(struct io_json_work *w, struct run_ctx *ctx)
{
    *w = (struct io_json_work){.ctx = ctx};
    CN_TRY(pc_array_open(&w->frames, ctx, sizeof(struct jframe), PC_HINT_GROW));
    w->open = true;
    cn_status status = pc_array_open(&w->sizes, ctx, sizeof(struct jsize), PC_HINT_GROW);
    if (status == CN_OK) status = pc_array_open(&w->members, ctx, sizeof(struct jmember), PC_HINT_GROW);
    if (status != CN_OK) io_json_work_close(w);
    return status;
}

void io_json_work_close(struct io_json_work *w)
{
    if (w->open) {
        pc_array_close(&w->members);
        pc_array_close(&w->sizes);
        pc_array_close(&w->frames);
    }
    w->open = false;
}

uint64_t io_json_ws(struct io_nt_line *line, uint64_t pos)
{
    return skip_ws(line, pos);
}

cn_status io_json_check(struct io_nt_line *line, struct io_json_work *w, uint64_t pos, uint64_t *end, uint8_t *kind,
                        uint64_t *err_pos, const char **reason)
{
    struct jerr e = {.pos = pos, .reason = "not a JSON value"};
    int c = 0;
    cn_status status = peek(line, pos, &c);
    *kind = status == CN_OK ? kind_of(c) : 0;
    if (status == CN_OK && *kind == 0) status = bad(&e, pos, "not a JSON value");
    if (status == CN_OK) {
        struct jscan s = {.line = line, .w = w, .e = &e};
        status = scan(&s, pos, end);
    }
    if (status == CN_ERR_IMPORT_CORRUPT) {
        *err_pos = e.pos;
        *reason = e.reason;
    }
    return status;
}

cn_status io_json_members(struct io_nt_line *line, struct io_json_work *w, uint64_t pos, io_json_member_fn *member,
                          void *ctx)
{
    struct jerr e = {0};
    uint64_t p = skip_ws(line, pos + 1);
    int c = 0;
    CN_TRY(peek(line, p, &c));
    if (c == '}') return CN_OK;
    for (;;) {
        uint64_t key_end = 0, value = 0, value_end = 0;
        CN_TRY(scan_string(line, p, &key_end, &e));
        value = skip_ws(line, skip_ws(line, key_end) + 1);
        struct jscan s = {.line = line, .w = w, .e = &e};
        CN_TRY(scan(&s, value, &value_end));
        CN_TRY(member(ctx, p, value, value_end));
        p = skip_ws(line, value_end);
        CN_TRY(peek(line, p, &c));
        if (c == '}') return CN_OK;
        p = skip_ws(line, p + 1);
    }
}

/* Values */

static cn_status fail_value(struct run_ctx *ctx, cn_status code, const char *message)
{
    return base_error_set(ctx->error, code, 0, message);
}

/* A number; a decimal longer than the scratch area is built, and its builder already holds the tag. */
static cn_status value_number(struct run_ctx *ctx, struct io_nt_line *line, uint64_t pos, uint8_t *scratch,
                              struct val_builder *builder, bool *built, val_ref *out)
{
    struct jerr e = {0};
    uint64_t end = 0;
    CN_TRY(scan_number(line, pos, &end, &e));
    int64_t value = 0;
    struct text t = {0};
    struct base_src src = text_src(&t, line, pos, end);
    switch (classify(line, pos, end, &value)) {
    case NUM_INTEGER:
        out->tag = FMT_TAG_INTEGER;
        out->u.i = value;
        return CN_OK;
    case NUM_FLOAT: {
        double d = 0;
        if (float_of(line, pos, end, &d) != CN_OK) return fail_value(ctx, CN_ERR_IMPORT_CORRUPT, "number out of range");
        out->tag = FMT_TAG_FLOAT;
        out->u.f = d;
        return CN_OK;
    }
    default: {
        struct scratch_sink sink = {.sink = {.write = scratch_write}, .buf = scratch};
        cn_status status = val_dec_parse(&src, &sink.sink);
        if (status == CN_OK) {
            if (sink.n == 0) return CN_ERR_INTERNAL;
            out->tag = FMT_TAG_DECIMAL;
            out->u.s = (cn_slice){scratch + 1, sink.n - 1};
            return CN_OK;
        }
        if (status != CN_ERR_IMPORT_LIMIT) return status;
        struct put_sink put = {.sink = {.write = put_write}, .builder = builder, .skip = 1};
        status = val_builder_init_encoded(builder, ctx, FMT_TAG_DECIMAL);
        if (status == CN_OK) status = val_dec_parse(&src, &put.sink);
        if (status == CN_OK) status = val_builder_finish(builder, out);
        if (status != CN_OK) {
            val_builder_close(builder);
            return status;
        }
        *built = true;
        return CN_OK;
    }
    }
}

/* Collects a decoded string's bytes into a buffer of at least the string's length. */
struct collect {
    uint8_t *buf;
    uint64_t n;
};

static cn_status collect_piece(void *ctx, cn_slice piece)
{
    struct collect *c = ctx;
    memcpy(c->buf + c->n, piece.ptr, piece.len);
    c->n += piece.len;
    return CN_OK;
}

static cn_status value_string(struct run_ctx *ctx, struct io_nt_line *line, uint64_t pos, uint8_t *scratch,
                              struct val_builder *builder, bool *built, val_ref *out)
{
    uint64_t len = 0;
    uint8_t chunk[JSON_CHUNK];
    CN_TRY(string_len(line, pos, &len));
    if (len <= FMT_INLINE_VALUE_MAX) {
        struct collect c = {.buf = scratch};
        CN_TRY(io_json_string(line, pos, chunk, JSON_CHUNK, collect_piece, &c, nullptr));
        out->tag = FMT_TAG_STRING;
        out->u.s = (cn_slice){scratch, c.n};
        return CN_OK;
    }
    cn_status status = val_builder_init_encoded(builder, ctx, FMT_TAG_STRING);
    if (status == CN_OK) status = put_leb(builder, len);
    if (status == CN_OK) status = io_json_string(line, pos, chunk, JSON_CHUNK, put_piece, builder, nullptr);
    if (status == CN_OK) status = val_builder_finish(builder, out);
    if (status != CN_OK) {
        val_builder_close(builder);
        return status;
    }
    *built = true;
    return CN_OK;
}

static cn_status value_container(struct run_ctx *ctx, struct io_nt_line *line, struct io_json_work *w, uint64_t pos,
                                 int c, struct val_builder *builder, bool *built, val_ref *out)
{
    struct jerr e = {0};
    struct jscan measure = {.line = line, .w = w, .e = &e, .sizes = true};
    uint64_t end = 0;
    cn_status status = scan(&measure, pos, &end);
    if (status != CN_OK) return status == CN_ERR_IMPORT_CORRUPT ? fail_value(ctx, status, e.reason) : status;
    const uint8_t tag = c == '[' ? (uint8_t)FMT_TAG_LIST : (uint8_t)FMT_TAG_MAP;
    struct jscan wr = {.line = line, .w = w, .e = &e, .n_sizes = measure.ordinal};
    status = val_builder_init_encoded(builder, ctx, tag);
    if (status == CN_OK) status = write_tree(&wr, builder, pos);
    if (status == CN_OK) {
        status = val_builder_finish(builder, out);
        if (status == CN_ERR_ARGUMENT) status = CN_ERR_INTERNAL;
    }
    if (status != CN_OK) {
        val_builder_close(builder);
        /* an out-of-range number inside is found only when it is written */
        return status == CN_ERR_IMPORT_CORRUPT ? fail_value(ctx, status, e.reason) : status;
    }
    *built = true;
    return CN_OK;
}

cn_status io_json_value(struct run_ctx *ctx, struct io_nt_line *line, struct io_json_work *w, uint64_t pos,
                        uint8_t *scratch, struct val_builder *builder, bool *built, val_ref *out)
{
    *built = false;
    *out = (val_ref){0};
    int c = 0;
    CN_TRY(peek(line, pos, &c));
    switch (c) {
    case 'n': out->tag = FMT_TAG_NULL; return CN_OK;
    case 't': out->tag = FMT_TAG_TRUE; return CN_OK;
    case 'f': out->tag = FMT_TAG_FALSE; return CN_OK;
    case '"': return value_string(ctx, line, pos, scratch, builder, built, out);
    case '[':
    case '{': return value_container(ctx, line, w, pos, c, builder, built, out);
    default: return value_number(ctx, line, pos, scratch, builder, built, out);
    }
}
