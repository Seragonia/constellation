/* Normalized keys: a rank byte per value, then its order-preserving component, both chosen by the mode. */
#include "val_internal.h"

enum : uint8_t { ITEM_MARK = 0x01, END_MARK = 0x00, ESCAPE = 0xFF, TAG_COUNT = FMT_TAG_OBJECT_PATH + 1 };

/* The ranks of the other modes. Cypher's are those of fmt. A rank of 0 marks a type that the mode does not order. */
static const uint8_t cypher_ranks[TAG_COUNT] = {
    [FMT_TAG_NULL] = FMT_RANK_NULL,
    [FMT_TAG_FALSE] = FMT_RANK_BOOLEAN,
    [FMT_TAG_TRUE] = FMT_RANK_BOOLEAN,
    [FMT_TAG_INTEGER] = FMT_RANK_NUMBER,
    [FMT_TAG_FLOAT] = FMT_RANK_NUMBER,
    [FMT_TAG_DECIMAL] = FMT_RANK_NUMBER,
    [FMT_TAG_STRING] = FMT_RANK_STRING,
    [FMT_TAG_LIST] = FMT_RANK_LIST,
    [FMT_TAG_MAP] = FMT_RANK_MAP,
    [FMT_TAG_NODE] = FMT_RANK_NODE,
    [FMT_TAG_RELATIONSHIP] = FMT_RANK_RELATIONSHIP,
    [FMT_TAG_PATH] = FMT_RANK_PATH,
    [FMT_TAG_DATE] = FMT_RANK_DATE,
    [FMT_TAG_LOCAL_TIME] = FMT_RANK_LOCAL_TIME,
    [FMT_TAG_TIME] = FMT_RANK_TIME,
    [FMT_TAG_LOCAL_DATETIME] = FMT_RANK_LOCAL_DATETIME,
    [FMT_TAG_DATETIME] = FMT_RANK_DATETIME,
    [FMT_TAG_DURATION] = FMT_RANK_DURATION,
};

static const uint8_t sql_ranks[TAG_COUNT] = {
    [FMT_TAG_FALSE] = 0x10,        [FMT_TAG_TRUE] = 0x10,           [FMT_TAG_INTEGER] = 0x11,
    [FMT_TAG_FLOAT] = 0x11,        [FMT_TAG_DECIMAL] = 0x11,        [FMT_TAG_STRING] = 0x12,
    [FMT_TAG_BYTES] = 0x13,        [FMT_TAG_DATE] = 0x14,           [FMT_TAG_LOCAL_TIME] = 0x15,
    [FMT_TAG_TIME] = 0x16,         [FMT_TAG_LOCAL_DATETIME] = 0x17, [FMT_TAG_DATETIME] = 0x18,
    [FMT_TAG_DURATION] = 0x19,     [FMT_TAG_LIST] = 0x1A,           [FMT_TAG_NODE] = 0x1B,
    [FMT_TAG_RELATIONSHIP] = 0x1C, [FMT_TAG_NULL] = 0x2F,
};

/* TinkerPop's type order: null, boolean, number, date, string, UUID, vertex, edge, property, path, set, list, map. */
static const uint8_t gremlin_ranks[TAG_COUNT] = {
    [FMT_TAG_NULL] = 0x10,           [FMT_TAG_FALSE] = 0x11,       [FMT_TAG_TRUE] = 0x11,
    [FMT_TAG_INTEGER] = 0x12,        [FMT_TAG_FLOAT] = 0x12,       [FMT_TAG_DECIMAL] = 0x12,
    [FMT_TAG_DATE] = 0x13,           [FMT_TAG_LOCAL_TIME] = 0x14,  [FMT_TAG_TIME] = 0x15,
    [FMT_TAG_LOCAL_DATETIME] = 0x16, [FMT_TAG_DATETIME] = 0x17,    [FMT_TAG_DURATION] = 0x18,
    [FMT_TAG_STRING] = 0x19,         [FMT_TAG_UUID] = 0x1A,        [FMT_TAG_NODE] = 0x1B,
    [FMT_TAG_RELATIONSHIP] = 0x1C,   [FMT_TAG_PROPERTY] = 0x1D,    [FMT_TAG_PATH] = 0x1E,
    [FMT_TAG_VALUE_MAP] = 0x21,      [FMT_TAG_OBJECT_PATH] = 0x1E, [FMT_TAG_SET] = 0x1F,
    [FMT_TAG_LIST] = 0x20,           [FMT_TAG_MAP] = 0x21,         [FMT_TAG_BYTES] = 0x22,
};

/* SPARQL's ORDER BY: unbound, blank nodes, IRIs, then literals; a dateTime or time with or without zone share a rank.
 */
static const uint8_t sparql_value_ranks[TAG_COUNT] = {
    [FMT_TAG_UNBOUND] = 0x10,     [FMT_TAG_BLANK_NODE] = 0x11,     [FMT_TAG_IRI] = 0x12,
    [FMT_TAG_FALSE] = 0x13,       [FMT_TAG_TRUE] = 0x13,           [FMT_TAG_INTEGER] = 0x14,
    [FMT_TAG_FLOAT] = 0x14,       [FMT_TAG_DECIMAL] = 0x14,        [FMT_TAG_DATE] = 0x15,
    [FMT_TAG_DATETIME] = 0x16,    [FMT_TAG_LOCAL_DATETIME] = 0x16, [FMT_TAG_TIME] = 0x17,
    [FMT_TAG_LOCAL_TIME] = 0x17,  [FMT_TAG_DURATION] = 0x18,       [FMT_TAG_STRING] = 0x19,
    [FMT_TAG_RDF_LITERAL] = 0x1A,
};

/* Term identity: each native type stands for the literals of one datatype. */
static const uint8_t sparql_term_ranks[TAG_COUNT] = {
    [FMT_TAG_UNBOUND] = 0x10,     [FMT_TAG_BLANK_NODE] = 0x11,     [FMT_TAG_IRI] = 0x12,
    [FMT_TAG_FALSE] = 0x13,       [FMT_TAG_TRUE] = 0x13,           [FMT_TAG_INTEGER] = 0x14,
    [FMT_TAG_DECIMAL] = 0x15,     [FMT_TAG_FLOAT] = 0x16,          [FMT_TAG_DATE] = 0x17,
    [FMT_TAG_DATETIME] = 0x18,    [FMT_TAG_LOCAL_DATETIME] = 0x19, [FMT_TAG_TIME] = 0x1A,
    [FMT_TAG_LOCAL_TIME] = 0x1B,  [FMT_TAG_DURATION] = 0x1C,       [FMT_TAG_STRING] = 0x1D,
    [FMT_TAG_RDF_LITERAL] = 0x1E,
};

uint8_t val_rank(uint8_t mode, uint8_t tag)
{
    static const uint8_t *const ranks[] = {
        [VAL_CMP_CYPHER] = cypher_ranks,
        [VAL_CMP_SQL] = sql_ranks,
        [VAL_CMP_GREMLIN] = gremlin_ranks,
        [VAL_CMP_SPARQL_TERM] = sparql_term_ranks,
        [VAL_CMP_SPARQL_VALUE] = sparql_value_ranks,
    };
    return tag < TAG_COUNT && mode < sizeof ranks / sizeof ranks[0] && ranks[mode] ? ranks[mode][tag] : 0;
}

static void put_be(struct val_out *out, uint64_t value, uint32_t size)
{
    uint8_t bytes[8] = {0};
    for (uint32_t i = 0; i < size; i++) bytes[i] = (uint8_t)(value >> (8 * (size - 1 - i)));
    val_out_put(out, bytes, size);
}

/* Signed fields have the sign bit flipped, so memcmp order is numeric order. */
static void put_i64(struct val_out *out, int64_t value)
{
    put_be(out, (uint64_t)value ^ (1ull << 63), 8);
}

static void put_i32(struct val_out *out, int32_t value)
{
    put_be(out, (uint32_t)value ^ (1u << 31), 4);
}

static void put_ids(struct val_out *out, const uint8_t *raw, uint64_t count)
{
    for (uint64_t i = 0; i < count; i++) put_be(out, (uint64_t)val_rd_i64(raw + 8 * i), 8);
}

/* 0x00 inside the text becomes 0x00 0xFF. */
static void put_escaped(struct val_out *out, cn_slice text)
{
    static const uint8_t escaped_zero[2] = {0x00, ESCAPE};
    uint64_t run = 0;
    for (uint64_t i = 0; i < text.len; i++) {
        if (text.ptr[i] != 0) continue;
        val_out_put(out, text.ptr + run, i - run);
        val_out_put(out, escaped_zero, sizeof escaped_zero);
        run = i + 1;
    }
    val_out_put(out, text.ptr + run, text.len - run);
}

/* The escaped text, then 0x00 0x00, so a prefix sorts first. */
static void put_string(struct val_out *out, cn_slice text)
{
    static const uint8_t end[2] = {0x00, 0x00};
    put_escaped(out, text);
    val_out_put(out, end, sizeof end);
}

/* Like put_string, but the text of a large value is read in pieces, and a read error stays in its status. */
static void put_span(struct val_out *out, const struct val_span *text)
{
    static const uint8_t end[2] = {0x00, 0x00};
    uint8_t piece[256];
    if (text->large == nullptr) {
        put_string(out, (cn_slice){text->ptr, text->len});
        return;
    }
    for (uint64_t pos = 0; pos < text->len; pos += sizeof piece) {
        uint32_t n = text->len - pos < sizeof piece ? (uint32_t)(text->len - pos) : (uint32_t)sizeof piece;
        const uint8_t *bytes = val_span_at(text, pos, piece, n);
        if (bytes == nullptr) return;
        put_escaped(out, (cn_slice){bytes, n});
    }
    val_out_put(out, end, sizeof end);
}

/* Gremlin keeps the numeric type after the value, so 1 and 1.0 are not equivalent. A term keeps -0.0 apart, and also a
 * decimal's scale. */
static void put_number(struct val_out *out, uint8_t mode, const val_ref *value, const struct val_num *num)
{
    val_num_key(num, out);
    if (mode == VAL_CMP_GREMLIN) val_out_byte(out, value->tag);
    if (mode == VAL_CMP_SPARQL_TERM && value->tag == FMT_TAG_FLOAT) val_out_byte(out, !val_negative_zero(value));
    if (mode == VAL_CMP_SPARQL_TERM && value->tag == FMT_TAG_DECIMAL) put_i64(out, num->scale);
}

static void put_duration(struct val_out *out, const uint8_t *raw)
{
    struct val_num length;
    val_num_from_duration(raw, &length);
    val_num_key(&length, out);
    put_i64(out, val_rd_i64(raw));
    put_i64(out, val_rd_i64(raw + 8));
    put_i64(out, val_rd_i64(raw + 16));
    put_i32(out, (int32_t)val_rd_u32(raw + 24));
}

static void put_interval(struct val_out *out, const uint8_t *raw)
{
    struct val_interval interval;
    val_interval_of(raw, &interval);
    val_out_byte(out, interval.order_class);
    put_i64(out, interval.months);
    val_num_key(&interval.daytime, out);
}

/* SPARQL values put a dateTime or time with a zone and one without on the same time line, with the zoned one first on a
 * tie. */
static void put_temporal(struct val_out *out, uint8_t mode, uint8_t tag, const uint8_t *raw)
{
    int64_t first = val_rd_i64(raw);
    int32_t offset = (int32_t)val_rd_u32(raw + (tag == FMT_TAG_TIME ? 8 : 12));
    bool term = mode == VAL_CMP_SPARQL_TERM;
    switch (tag) {
    case FMT_TAG_TIME: put_i64(out, term ? first : first - (int64_t)offset * 1000000000); break;
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
        put_i64(out, first);
        put_be(out, val_rd_u32(raw + 8), 4);
        break;
    default: put_i64(out, first); break;
    }
    if (term && (tag == FMT_TAG_TIME || tag == FMT_TAG_DATETIME)) put_i32(out, offset);
    if (mode == VAL_CMP_SPARQL_VALUE && tag != FMT_TAG_DATE)
        val_out_byte(out, tag == FMT_TAG_LOCAL_TIME || tag == FMT_TAG_LOCAL_DATETIME);
}

static bool put_literal(struct val_out *out, const struct val_span *body)
{
    struct val_literal literal;
    if (!val_literal_of(body, &literal)) return false;
    put_span(out, &literal.lexical);
    put_span(out, &literal.language);
    put_be(out, literal.datatype, 8);
    val_out_byte(out, literal.direction);
    return true;
}

/* A relationship is its graph and rel_id. Its endpoints and type are not part of its identity. */
static void put_relationship(struct val_out *out, const uint8_t *raw)
{
    put_ids(out, raw, 1);
    put_ids(out, raw + VAL_REL_ID_OFFSET, 1);
}

static void put_property(struct val_out *out, cn_slice body)
{
    const uint8_t *owner = body.ptr + 1;
    val_out_byte(out, body.ptr[0]);
    if (body.ptr[0] == FMT_TAG_PROPERTY) {
        put_ids(out, owner + 1, 6);
        return;
    }
    if (body.ptr[0] == FMT_TAG_NODE) {
        put_ids(out, owner, 4);
        return;
    }
    put_relationship(out, owner);
    put_ids(out, owner + VAL_REL_BYTES, 2);
}

static void put_scalar(struct val_out *out, uint8_t mode, const val_ref *value)
{
    const uint8_t *raw = value->u.raw;
    val_out_byte(out, val_rank(mode, value->tag));
    switch (value->tag) {
    case FMT_TAG_NULL:
    case FMT_TAG_UNBOUND: break;
    case FMT_TAG_FALSE: val_out_byte(out, 0); break;
    case FMT_TAG_TRUE: val_out_byte(out, 1); break;
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT:
    case FMT_TAG_DECIMAL: {
        struct val_num num;
        bool ok = val_num_from_ref(value, &num);
        CN_ASSERT(ok);
        put_number(out, mode, value, &num);
        break;
    }
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
    case FMT_TAG_IRI: put_string(out, value->u.s); break;
    case FMT_TAG_DURATION:
        if (mode == VAL_CMP_CYPHER || mode == VAL_CMP_GREMLIN)
            put_duration(out, raw);
        else
            put_interval(out, raw);
        break;
    case FMT_TAG_NODE: put_ids(out, raw, 2); break;
    case FMT_TAG_RELATIONSHIP: put_relationship(out, raw); break;
    case FMT_TAG_UUID: val_out_put(out, raw, 16); break;
    case FMT_TAG_BLANK_NODE: put_ids(out, raw, 1); break;
    case FMT_TAG_RDF_LITERAL: {
        bool ok = put_literal(out, &(struct val_span){.ptr = value->u.s.ptr, .len = value->u.s.len});
        CN_ASSERT(ok);
        break;
    }
    case FMT_TAG_PROPERTY: put_property(out, value->u.s); break;
    default: put_temporal(out, mode, value->tag, raw); break;
    }
}

bool val_keyable(uint8_t mode, const val_ref *item)
{
    if (val_rank(mode, item->tag) == 0) return false;
    if (mode != VAL_CMP_SQL || item->tag != FMT_TAG_DURATION) return true;
    struct val_interval interval;
    val_interval_of(item->u.raw, &interval);
    return interval.order_class != VAL_INTERVAL_MIXED;
}

/* An item longer than an inline value, read from its span in pieces. A read error stays in the status of the large
 * value. */
static void put_big(struct val_out *out, uint8_t mode, const struct val_item *item)
{
    struct val_num num;
    val_out_byte(out, val_rank(mode, item->v.tag));
    switch (item->v.tag) {
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
    case FMT_TAG_IRI: put_span(out, &item->span); break;
    case FMT_TAG_RDF_LITERAL: (void)put_literal(out, &item->span); break;
    case FMT_TAG_DECIMAL:
        if (val_num_from_span(&item->span, &num)) put_number(out, mode, &item->v, &num);
        break;
    default: (void)val_large_fail(item->span.large); break;
    }
}

/* Out of line, so its walk never shares a frame with the window of a large value. */
[[gnu::noinline]] static cn_status key_walk(struct val_out *out, uint8_t mode, const val_ref *value,
                                            struct val_large *large)
{
    struct val_walk walk;
    struct val_item item = {0};
    val_walk_init(&walk, value, large);
    while (out->status == CN_OK) {
        if (!val_walk_next(&walk, &item)) return val_walk_error(&walk);
        if (item.ev == VAL_EV_DONE) break;
        if ((item.ev == VAL_EV_SCALAR || item.ev == VAL_EV_BEGIN) && item.in != VAL_IN_NONE && item.in != VAL_IN_MAP)
            val_out_byte(out, ITEM_MARK);
        if (item.ev != VAL_EV_KEY && item.ev != VAL_EV_END && !val_keyable(mode, &item.v)) return CN_ERR_TYPE;
        switch (item.ev) {
        case VAL_EV_SCALAR:
            if (item.span.large != nullptr)
                put_big(out, mode, &item);
            else
                put_scalar(out, mode, &item.v);
            break;
        case VAL_EV_BEGIN: val_out_byte(out, val_rank(mode, item.v.tag)); break;
        case VAL_EV_KEY: {
            struct val_span text = val_item_bytes(&item);
            val_out_byte(out, ITEM_MARK);
            if (mode == VAL_CMP_GREMLIN) val_out_byte(out, val_rank(mode, FMT_TAG_STRING));
            put_span(out, &text);
            break;
        }
        default: val_out_byte(out, END_MARK); break;
        }
    }
    if (large != nullptr && large->status != CN_OK) return large->status;
    return val_out_flush(out);
}

/* Holds the window of the large value apart from the frame of the walk. */
[[gnu::noinline]] static cn_status key_large(struct val_out *out, uint8_t mode, const val_ref *value,
                                             struct buf_pool *pool)
{
    struct val_large large;
    val_large_init(&large, pool, value);
    return key_walk(out, mode, value, &large);
}

cn_status val_key(const val_ref *value, uint8_t mode, struct buf_pool *pool, struct val_sink *key_out)
{
    struct val_out out = {.sink = key_out};
    if (mode < VAL_CMP_CYPHER || mode > VAL_CMP_SPARQL_VALUE) return CN_ERR_ARGUMENT;
    if (value->tag != FMT_TAG_LOB_REF) return key_walk(&out, mode, value, nullptr);
    return pool == nullptr ? CN_ERR_ARGUMENT : key_large(&out, mode, value, pool);
}
