/* Turns test literals into fmt value encodings, with an explicit stack for nesting. */
#include "val_lit.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { LIT_DEPTH = 64, LIT_RING = 16 };

struct writer {
    uint8_t *bytes;
    uint32_t cap;
    uint32_t len;
    bool ok;
};

struct frame {
    uint8_t tag;
    uint32_t body_start;
    uint64_t count;
};

static void put(struct writer *writer, const void *src, uint32_t n)
{
    if (!writer->ok || writer->cap - writer->len < n) {
        writer->ok = false;
        return;
    }
    memcpy(writer->bytes + writer->len, src, n);
    writer->len += n;
}

static void put_le(struct writer *writer, uint64_t value, uint32_t size)
{
    uint8_t bytes[8] = {0};
    for (uint32_t i = 0; i < size; i++) bytes[i] = (uint8_t)(value >> (8 * i));
    put(writer, bytes, size);
}

static void put_byte(struct writer *writer, uint8_t byte)
{
    put(writer, &byte, 1);
}

static void put_leb(struct writer *writer, uint64_t value)
{
    uint8_t bytes[10];
    base_wcursor cur = {bytes, bytes + sizeof bytes};
    bool ok = base_wr_leb128(&cur, value);
    CN_ASSERT(ok);
    put(writer, bytes, (uint32_t)(cur.p - bytes));
}

static cn_status sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct test_sink *out = (struct test_sink *)(void *)sink;
    if (out->cap - out->len < n) return CN_ERR_ARGUMENT;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

struct test_sink test_sink_of(uint8_t *bytes, uint32_t cap)
{
    return (struct test_sink){{sink_write}, bytes, cap, 0};
}

static const char *skip_space(const char *text)
{
    while (*text == ' ') text++;
    return text;
}

static bool starts(const char *text, const char *word)
{
    return strncmp(text, word, strlen(word)) == 0;
}

/* Reads the integers (a, b, ...) after a name. *count gets how many there are. */
static const char *args_read(const char *text, int64_t *args, uint32_t max, uint32_t *count)
{
    *count = 0;
    if (*text != '(') return nullptr;
    text++;
    while (*count < max) {
        char *end = nullptr;
        args[(*count)++] = strtoll(skip_space(text), &end, 10);
        text = skip_space(end);
        if (*text == ')') return text + 1;
        if (*text != ',') return nullptr;
        text++;
    }
    return nullptr;
}

/* 'text' with \0 for a zero byte, as a string, or as bytes or an IRI after a b or i prefix. */
static const char *quoted_read(const char *text, struct writer *writer, uint8_t tag)
{
    uint8_t content[1024];
    uint32_t len = 0;
    for (text++; *text != '\'' && *text != 0 && len < sizeof content; text++) {
        if (text[0] == '\\' && text[1] == '0') {
            content[len++] = 0;
            text++;
        } else {
            content[len++] = (uint8_t)*text;
        }
    }
    if (*text != '\'') return nullptr;
    put_byte(writer, tag);
    put_leb(writer, len);
    put(writer, content, len);
    return text + 1;
}

static const char *number_read(const char *text, struct writer *writer)
{
    char *end = nullptr;
    size_t span = strspn(text, "+-0123456789");
    if (text[span] == '.' || text[span] == 'e' || text[span] == 'E') {
        double value = strtod(text, &end);
        put_byte(writer, FMT_TAG_FLOAT);
        uint64_t bits = 0;
        memcpy(&bits, &value, sizeof bits);
        put_le(writer, bits, 8);
        return end;
    }
    long long value = strtoll(text, &end, 10);
    if (end == text) return nullptr;
    put_byte(writer, FMT_TAG_INTEGER);
    put_le(writer, (uint64_t)value, 8);
    return end;
}

static const char *decimal_read(const char *text, struct writer *writer)
{
    size_t span = strspn(text, "+-0123456789.eE");
    cn_slice bytes = {(const uint8_t *)text, span};
    struct base_src src = base_src_slice(&bytes);
    struct test_sink sink = test_sink_of(writer->bytes + writer->len, writer->cap - writer->len);
    if (val_dec_parse(&src, &sink.sink) != CN_OK) return nullptr;
    writer->len += sink.len;
    return text + span;
}

/* L('lexical', datatype, 'language', direction): an RDF literal. */
static const char *literal_read(const char *text, struct writer *writer)
{
    uint8_t parts[2][256];
    uint32_t lens[2] = {0, 0};
    int64_t numbers[2] = {0, 0};
    text += 2;
    for (uint32_t part = 0; part < 2; part++) {
        struct writer scratch = {parts[part], sizeof parts[part], 0, true};
        text = quoted_read(skip_space(text), &scratch, FMT_TAG_STRING);
        if (text == nullptr || !scratch.ok) return nullptr;
        lens[part] = scratch.len;
        char *end = nullptr;
        text = skip_space(text);
        if (*text++ != ',') return nullptr;
        numbers[part] = strtoll(skip_space(text), &end, 10);
        text = skip_space(end);
        if (*text++ != (part == 0 ? ',' : ')')) return nullptr;
    }
    put_byte(writer, FMT_TAG_RDF_LITERAL);
    put(writer, parts[0] + 1, lens[0] - 1);
    put_le(writer, (uint64_t)numbers[0], 8);
    put(writer, parts[1] + 1, lens[1] - 1);
    put_byte(writer, (uint8_t)numbers[1]);
    return text;
}

struct fixed_kind {
    const char *name;
    uint8_t tag;
    uint8_t sizes[6];
};

static const struct fixed_kind fixed_kinds[] = {
    {"N", FMT_TAG_NODE, {8, 8}},
    {"R", FMT_TAG_RELATIONSHIP, {8, 8, 8, 8, 8}},
    {"date", FMT_TAG_DATE, {8}},
    {"ldt", FMT_TAG_LOCAL_DATETIME, {8, 4}},
    {"lt", FMT_TAG_LOCAL_TIME, {8}},
    {"dt", FMT_TAG_DATETIME, {8, 4, 4, 2}},
    {"dur", FMT_TAG_DURATION, {8, 8, 8, 4}},
    {"t", FMT_TAG_TIME, {8, 4}},
    {"U", FMT_TAG_UUID, {8, 8}},
    {"bn", FMT_TAG_BLANK_NODE, {8}},
};

/* A fixed-size value. Inside a path, a node or relationship goes without its tag, and a relationship goes with its
 * direction. */
static const char *fixed_read(const char *text, struct writer *writer, bool in_path)
{
    bool reversed = *text == '<';
    text += reversed;
    for (uint32_t k = 0; k < sizeof fixed_kinds / sizeof fixed_kinds[0]; k++) {
        const struct fixed_kind *kind = &fixed_kinds[k];
        if (!starts(text, kind->name) || text[strlen(kind->name)] != '(') continue;
        int64_t args[6] = {0};
        uint32_t count = 0;
        text = args_read(text + strlen(kind->name), args, 6, &count);
        if (text == nullptr) return nullptr;
        if (!in_path) put_byte(writer, kind->tag);
        for (uint32_t i = 0; i < 6 && kind->sizes[i] != 0; i++) put_le(writer, (uint64_t)args[i], kind->sizes[i]);
        if (in_path && kind->tag == FMT_TAG_RELATIONSHIP) put_byte(writer, reversed);
        return text;
    }
    return nullptr;
}

static const char *scalar_read(const char *text, struct writer *writer, bool in_path)
{
    static const struct {
        const char *word;
        uint8_t tag;
        double value;
    } words[] = {{"null", FMT_TAG_NULL, 0},
                 {"true", FMT_TAG_TRUE, 0},
                 {"false", FMT_TAG_FALSE, 0},
                 {"unbound", FMT_TAG_UNBOUND, 0},
                 {"NaN", FMT_TAG_FLOAT, (double)NAN},
                 {"-Inf", FMT_TAG_FLOAT, -(double)INFINITY},
                 {"Inf", FMT_TAG_FLOAT, (double)INFINITY}};
    for (uint32_t i = 0; i < sizeof words / sizeof words[0]; i++) {
        if (!starts(text, words[i].word)) continue;
        put_byte(writer, words[i].tag);
        if (words[i].tag == FMT_TAG_FLOAT) {
            uint64_t bits = 0;
            memcpy(&bits, &words[i].value, sizeof bits);
            put_le(writer, bits, 8);
        }
        return text + strlen(words[i].word);
    }
    if (*text == '\'') return quoted_read(text, writer, FMT_TAG_STRING);
    if ((*text == 'b' || *text == 'i') && text[1] == '\'')
        return quoted_read(text + 1, writer, *text == 'b' ? FMT_TAG_BYTES : FMT_TAG_IRI);
    if (starts(text, "L(")) return literal_read(text, writer);
    if (*text == 'd' && text[1] != 'a' && text[1] != 't' && text[1] != 'u') return decimal_read(text + 1, writer);
    if ((*text >= '0' && *text <= '9') || *text == '-' || *text == '+') return number_read(text, writer);
    return fixed_read(text, writer, in_path);
}

static const char *key_read(const char *text, struct writer *writer)
{
    size_t span = strspn(text, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
    if (span == 0) return nullptr;
    put_leb(writer, span);
    put(writer, text, (uint32_t)span);
    text = skip_space(text + span);
    return *text == ':' ? text + 1 : nullptr;
}

/* Moves the body of the container right by the size of its head and writes the head before it. */
static void close_frame(struct writer *writer, const struct frame *frame)
{
    uint8_t head[24];
    base_wcursor cur = {head, head + sizeof head};
    uint32_t body_len = writer->len - frame->body_start;
    struct fmt_value_head value_head = {.count = frame->count, .byte_len = body_len, .tag = frame->tag};
    bool ok = fmt_value_head_encode(&value_head, &cur);
    CN_ASSERT(ok);
    uint32_t head_len = (uint32_t)(cur.p - head);
    if (writer->cap - writer->len < head_len) {
        writer->ok = false;
        return;
    }
    memmove(writer->bytes + frame->body_start + head_len, writer->bytes + frame->body_start, body_len);
    memcpy(writer->bytes + frame->body_start, head, head_len);
    writer->len += head_len;
}

static bool is_close(char next)
{
    return next == ']' || next == '}' || next == ')';
}

bool lit_encode(const char *text, uint8_t *out, uint32_t cap, uint32_t *len)
{
    struct writer writer = {out, cap, 0, true};
    struct frame stack[LIT_DEPTH];
    uint32_t depth = 0;
    bool want_value = true;
    while (text != nullptr && writer.ok) {
        text = skip_space(text);
        struct frame *top = depth > 0 ? &stack[depth - 1] : nullptr;
        bool in_path = top != nullptr && top->tag == FMT_TAG_PATH;
        if (want_value && !(top != nullptr && is_close(*text) && writer.len == top->body_start)) {
            if (top != nullptr && top->tag == FMT_TAG_MAP) text = key_read(text, &writer);
            if (text == nullptr) break;
            text = skip_space(text);
            uint8_t open = *text == '['         ? FMT_TAG_LIST
                           : *text == '{'       ? FMT_TAG_MAP
                           : starts(text, "P(") ? FMT_TAG_PATH
                                                : 0;
            if (open != 0) {
                if (depth == LIT_DEPTH) return false;
                stack[depth++] = (struct frame){open, writer.len, 0};
                text += open == FMT_TAG_PATH ? 2 : 1;
                continue;
            }
            if (in_path && (*text == 'R' || *text == '<')) top->count++;
            text = scalar_read(text, &writer, in_path);
            want_value = false;
            if (top != nullptr && !in_path) top->count++;
            continue;
        }
        if (top == nullptr) break;
        if (*text == ',' || (in_path && *text != ')')) {
            text += *text == ',';
            want_value = true;
            continue;
        }
        if (!is_close(*text)) return false;
        text++;
        if (top->tag == FMT_TAG_PATH) {
            uint8_t head[12] = {FMT_TAG_PATH};
            base_wcursor cur = {head + 1, head + sizeof head};
            bool ok = base_wr_leb128(&cur, top->count);
            CN_ASSERT(ok);
            uint32_t head_len = (uint32_t)(cur.p - head);
            uint32_t body_len = writer.len - top->body_start;
            if (writer.cap - writer.len < head_len) return false;
            memmove(writer.bytes + top->body_start + head_len, writer.bytes + top->body_start, body_len);
            memcpy(writer.bytes + top->body_start, head, head_len);
            writer.len += head_len;
        } else {
            close_frame(&writer, top);
        }
        depth--;
        want_value = false;
        if (depth > 0 && stack[depth - 1].tag != FMT_TAG_PATH) stack[depth - 1].count++;
    }
    *len = writer.len;
    return text != nullptr && writer.ok && depth == 0 && *skip_space(text) == 0;
}

val_ref lit(const char *text)
{
    static uint8_t ring[LIT_RING][LIT_BYTES];
    static uint32_t next;
    uint8_t *bytes = ring[next++ % LIT_RING];
    uint32_t len = 0;
    val_ref value;
    bool ok = lit_encode(text, bytes, LIT_BYTES, &len);
    if (!ok) printf("  bad literal %s\n", text);
    fflush(stdout);
    CN_ASSERT(ok);
    base_cursor cur = {bytes, bytes + len};
    ok = val_decode(&cur, &value) && cur.p == cur.end;
    if (!ok) printf("  literal does not decode: %s\n", text);
    fflush(stdout);
    CN_ASSERT(ok);
    return value;
}

uint32_t lit_key(const val_ref *value, uint8_t *key, uint32_t cap)
{
    return lit_key_in(VAL_CMP_CYPHER, value, key, cap);
}

uint32_t lit_key_in(uint8_t mode, const val_ref *value, uint8_t *key, uint32_t cap)
{
    struct test_sink sink = test_sink_of(key, cap);
    cn_status status = val_key(value, mode, nullptr, &sink.sink);
    CN_ASSERT(status == CN_OK);
    return sink.len;
}

int lit_bytes_order(const uint8_t *left, uint32_t left_len, const uint8_t *right, uint32_t right_len)
{
    uint32_t common = left_len < right_len ? left_len : right_len;
    int order = common == 0 ? 0 : memcmp(left, right, common);
    if (order != 0) return order < 0 ? -1 : 1;
    return (left_len > right_len) - (left_len < right_len);
}
