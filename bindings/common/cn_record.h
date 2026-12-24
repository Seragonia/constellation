/* Value records: one scalar cn_value as little-endian bytes with no pointers, so Java and Python decode it in their own
 * language. Shared by both bindings and the binding test stub. Layout after the 8-byte head (u32 type, u32 flags):
 *   BOOL u8 | INT64 i64 | FLOAT64 f64 bits | STRING, BYTES u64 len, bytes
 *   DECIMAL i64 scale, u8 negative, u64 digits_len, digits | DATE..DATETIME i64 days, i64 nanos, i32 offset, u32
 * zone_len, zone DURATION i64 months, i64 days, i64 seconds, i32 nanos | UUID 16 bytes | VECTOR u32 element, u32 dim,
 * data NODE u64 graph, id | RELATIONSHIP u64 graph, id, start, end, type key | PATH, LIST, SET, MAP, RDF_TRIPLE u64
 * count RDF_TERM u8 kind, u8 direction, u32 lexical_len, u16 datatype_len, u16 lang_len, lexical, datatype, lang NULL,
 * UNBOUND and any LARGE value: nothing (a LARGE value is read through cn_lob). */
#ifndef CN_RECORD_H
#define CN_RECORD_H

#include "constellation.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define CN_RECORD_HEAD 8u

struct cn_rec_out {
    uint8_t *p; /* null: count only */
    uint64_t n;
};

static inline void cn_rec_put(struct cn_rec_out *o, uint64_t v, uint32_t bytes)
{
    if (o->p)
        for (uint32_t i = 0; i < bytes; i++) o->p[o->n + i] = (uint8_t)(v >> (8 * i));
    o->n += bytes;
}

static inline void cn_rec_put_bytes(struct cn_rec_out *o, const void *src, uint64_t len)
{
    if (o->p && len) memcpy(o->p + o->n, src, (size_t)len);
    o->n += len;
}

static inline uint64_t cn_rec_vector_bytes(uint32_t element, uint32_t dim)
{
    static const uint8_t width[] = {0, 2, 4, 8, 1};
    return element >= 1 && element <= CN_VEC_I8 ? (uint64_t)width[element] * dim : UINT64_MAX;
}

static inline bool cn_rec_is_temporal(uint32_t type)
{
    return type >= CN_TYPE_DATE && type <= CN_TYPE_DATETIME;
}
static inline bool cn_rec_is_count(uint32_t type)
{
    return type == CN_TYPE_PATH || type == CN_TYPE_LIST || type == CN_TYPE_SET || type == CN_TYPE_MAP ||
           type == CN_TYPE_RDF_TRIPLE;
}

/* The single validator for both directions: the decoder accepts exactly what the encoder accepts, and nothing else. */
static inline bool cn_record_valid(const cn_value *v)
{
    if (v->type < CN_TYPE_NULL || v->type > CN_TYPE_UNBOUND || (v->flags & ~CN_VALUE_LARGE)) return false;
    // Reads a large value, with only its type: a string, bytes, decimal, vector, or RDF term; a lob reads through, a
    // list, set, map, path, or triple reads through a reader.
    if (v->flags)
        return v->type == CN_TYPE_STRING || v->type == CN_TYPE_BYTES || v->type == CN_TYPE_DECIMAL ||
               v->type == CN_TYPE_VECTOR || v->type == CN_TYPE_RDF_TERM || cn_rec_is_count(v->type);
    switch (v->type) {
    case CN_TYPE_BOOL: return v->u.boolean <= 1;
    case CN_TYPE_DECIMAL: {
        const char *d = v->u.decimal.digits;
        uint64_t n = v->u.decimal.digits_len;
        if (n == 0 || v->u.decimal.negative > 1 || (n > 1 && d[0] == '0')) return false;
        for (uint64_t i = 0; i < n; i++)
            if (d[i] < '0' || d[i] > '9') return false;
        return !(n == 1 && d[0] == '0' && v->u.decimal.negative);
    }
    case CN_TYPE_VECTOR: return cn_rec_vector_bytes(v->u.vector.element, v->u.vector.dim) != UINT64_MAX;
    case CN_TYPE_RDF_TERM:
        return v->u.term.kind >= CN_RDF_IRI && v->u.term.kind <= CN_RDF_LITERAL &&
               v->u.term.direction <= CN_RDF_DIR_RTL;
    default: return true;
    }
}

/* Writes v's record into o (a null o->p only counts its size). False: v is not valid. */
static inline bool cn_record_put(const cn_value *v, struct cn_rec_out *o)
{
    if (!cn_record_valid(v)) return false;
    cn_rec_put(o, v->type, 4);
    cn_rec_put(o, v->flags, 4);
    if (v->flags) return true;
    switch (v->type) {
    case CN_TYPE_BOOL: cn_rec_put(o, v->u.boolean, 1); break;
    case CN_TYPE_INT64: cn_rec_put(o, (uint64_t)v->u.i64, 8); break;
    case CN_TYPE_FLOAT64: {
        uint64_t bits;
        memcpy(&bits, &v->u.f64, 8);
        cn_rec_put(o, bits, 8);
        break;
    }
    case CN_TYPE_STRING:
    case CN_TYPE_BYTES:
        cn_rec_put(o, v->u.bytes.len, 8);
        cn_rec_put_bytes(o, v->u.bytes.ptr, v->u.bytes.len);
        break;
    case CN_TYPE_DECIMAL:
        cn_rec_put(o, (uint64_t)v->u.decimal.scale, 8);
        cn_rec_put(o, v->u.decimal.negative, 1);
        cn_rec_put(o, v->u.decimal.digits_len, 8);
        cn_rec_put_bytes(o, v->u.decimal.digits, v->u.decimal.digits_len);
        break;
    case CN_TYPE_DURATION:
        cn_rec_put(o, (uint64_t)v->u.duration.months, 8);
        cn_rec_put(o, (uint64_t)v->u.duration.days, 8);
        cn_rec_put(o, (uint64_t)v->u.duration.seconds, 8);
        cn_rec_put(o, (uint32_t)v->u.duration.nanos, 4);
        break;
    case CN_TYPE_UUID: cn_rec_put_bytes(o, v->u.uuid, 16); break;
    case CN_TYPE_VECTOR:
        cn_rec_put(o, v->u.vector.element, 4);
        cn_rec_put(o, v->u.vector.dim, 4);
        cn_rec_put_bytes(o, v->u.vector.data, cn_rec_vector_bytes(v->u.vector.element, v->u.vector.dim));
        break;
    case CN_TYPE_NODE:
        cn_rec_put(o, v->u.node.graph, 8);
        cn_rec_put(o, v->u.node.id, 8);
        break;
    case CN_TYPE_RELATIONSHIP:
        cn_rec_put(o, v->u.relationship.graph, 8);
        cn_rec_put(o, v->u.relationship.id, 8);
        cn_rec_put(o, v->u.relationship.start, 8);
        cn_rec_put(o, v->u.relationship.end, 8);
        uint64_t key;
        memcpy(&key, v->u.raw + 32, 8);
        cn_rec_put(o, key, 8);
        break;
    case CN_TYPE_RDF_TERM:
        cn_rec_put(o, v->u.term.kind, 1);
        cn_rec_put(o, v->u.term.direction, 1);
        cn_rec_put(o, v->u.term.lexical_len, 4);
        cn_rec_put(o, v->u.term.datatype_len, 2);
        cn_rec_put(o, v->u.term.lang_len, 2);
        cn_rec_put_bytes(o, v->u.term.lexical, v->u.term.lexical_len);
        cn_rec_put_bytes(o, v->u.term.datatype, v->u.term.datatype_len);
        cn_rec_put_bytes(o, v->u.term.lang, v->u.term.lang_len);
        break;
    default:
        if (cn_rec_is_temporal(v->type)) {
            cn_rec_put(o, (uint64_t)v->u.temporal.days, 8);
            cn_rec_put(o, (uint64_t)v->u.temporal.nanos, 8);
            cn_rec_put(o, (uint32_t)v->u.temporal.offset_seconds, 4);
            cn_rec_put(o, v->u.temporal.zone_len, 4);
            cn_rec_put_bytes(o, v->u.temporal.zone, v->u.temporal.zone_len);
        } else if (cn_rec_is_count(v->type)) {
            cn_rec_put(o, v->u.container.count, 8);
        }
    }
    return true;
}

struct cn_rec_in {
    const uint8_t *p, *end;
    bool ok;
};

static inline uint64_t cn_rec_get(struct cn_rec_in *in, uint32_t bytes)
{
    uint64_t v = 0;
    if (!in->ok || (uint64_t)(in->end - in->p) < bytes) return in->ok = false, 0;
    for (uint32_t i = 0; i < bytes; i++) v |= (uint64_t)in->p[i] << (8 * i);
    in->p += bytes;
    return v;
}

static inline const void *cn_rec_get_bytes(struct cn_rec_in *in, uint64_t len)
{
    const uint8_t *at = in->p;
    if (!in->ok || len > (uint64_t)(in->end - in->p)) return in->ok = false, nullptr;
    in->p += len;
    return len ? at : nullptr;
}

/* Reads one record of exactly len bytes. The pointers of *v point into r. False: malformed or invalid. */
static inline bool cn_record_get(const uint8_t *r, uint64_t len, cn_value *v)
{
    struct cn_rec_in in = {r, r + len, true};
    memset(v, 0, sizeof *v);
    v->type = (uint32_t)cn_rec_get(&in, 4);
    v->flags = (uint32_t)cn_rec_get(&in, 4);
    if (!in.ok || v->flags) return in.ok && in.p == in.end && cn_record_valid(v);
    switch (v->type) {
    case CN_TYPE_BOOL: v->u.boolean = (uint8_t)cn_rec_get(&in, 1); break;
    case CN_TYPE_INT64: v->u.i64 = (int64_t)cn_rec_get(&in, 8); break;
    case CN_TYPE_FLOAT64: {
        uint64_t bits = cn_rec_get(&in, 8);
        memcpy(&v->u.f64, &bits, 8);
        break;
    }
    case CN_TYPE_STRING:
    case CN_TYPE_BYTES:
        v->u.bytes.len = cn_rec_get(&in, 8);
        v->u.bytes.ptr = cn_rec_get_bytes(&in, v->u.bytes.len);
        break;
    case CN_TYPE_DECIMAL:
        v->u.decimal.scale = (int64_t)cn_rec_get(&in, 8);
        v->u.decimal.negative = (uint8_t)cn_rec_get(&in, 1);
        v->u.decimal.digits_len = cn_rec_get(&in, 8);
        v->u.decimal.digits = cn_rec_get_bytes(&in, v->u.decimal.digits_len);
        break;
    case CN_TYPE_DURATION:
        v->u.duration.months = (int64_t)cn_rec_get(&in, 8);
        v->u.duration.days = (int64_t)cn_rec_get(&in, 8);
        v->u.duration.seconds = (int64_t)cn_rec_get(&in, 8);
        v->u.duration.nanos = (int32_t)(uint32_t)cn_rec_get(&in, 4);
        break;
    case CN_TYPE_UUID: {
        const void *u = cn_rec_get_bytes(&in, 16);
        if (u) memcpy(v->u.uuid, u, 16);
        break;
    }
    case CN_TYPE_VECTOR: {
        v->u.vector.element = (uint32_t)cn_rec_get(&in, 4);
        v->u.vector.dim = (uint32_t)cn_rec_get(&in, 4);
        uint64_t bytes = cn_rec_vector_bytes(v->u.vector.element, v->u.vector.dim);
        if (bytes == UINT64_MAX) return false;
        v->u.vector.data = cn_rec_get_bytes(&in, bytes);
        break;
    }
    case CN_TYPE_NODE:
        v->u.node.graph = cn_rec_get(&in, 8);
        v->u.node.id = cn_rec_get(&in, 8);
        break;
    case CN_TYPE_RELATIONSHIP:
        v->u.relationship.graph = cn_rec_get(&in, 8);
        v->u.relationship.id = cn_rec_get(&in, 8);
        v->u.relationship.start = cn_rec_get(&in, 8);
        v->u.relationship.end = cn_rec_get(&in, 8);
        const uint64_t key = cn_rec_get(&in, 8);
        memcpy(v->u.raw + 32, &key, 8);
        break;
    case CN_TYPE_RDF_TERM:
        v->u.term.kind = (uint8_t)cn_rec_get(&in, 1);
        v->u.term.direction = (uint8_t)cn_rec_get(&in, 1);
        v->u.term.lexical_len = (uint32_t)cn_rec_get(&in, 4);
        v->u.term.datatype_len = (uint16_t)cn_rec_get(&in, 2);
        v->u.term.lang_len = (uint16_t)cn_rec_get(&in, 2);
        v->u.term.lexical = cn_rec_get_bytes(&in, v->u.term.lexical_len);
        v->u.term.datatype = cn_rec_get_bytes(&in, v->u.term.datatype_len);
        v->u.term.lang = cn_rec_get_bytes(&in, v->u.term.lang_len);
        break;
    default:
        if (cn_rec_is_temporal(v->type)) {
            v->u.temporal.days = (int64_t)cn_rec_get(&in, 8);
            v->u.temporal.nanos = (int64_t)cn_rec_get(&in, 8);
            v->u.temporal.offset_seconds = (int32_t)(uint32_t)cn_rec_get(&in, 4);
            v->u.temporal.zone_len = (uint32_t)cn_rec_get(&in, 4);
            v->u.temporal.zone = cn_rec_get_bytes(&in, v->u.temporal.zone_len);
        } else if (cn_rec_is_count(v->type)) {
            v->u.container.count = cn_rec_get(&in, 8);
        }
    }
    return in.ok && in.p == in.end && cn_record_valid(v);
}

#endif
