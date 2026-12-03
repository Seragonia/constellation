/* Thrift compact protocol reader and writer. Varints are read by their own loop: Parquet writers emit forms that are
 * not the shortest, which base_rd_leb128 refuses. */
#include "io_thrift.h"

#include <string.h>

static cn_status thrift_corrupt(struct io_thrift_reader *reader, uint64_t offset, const char *reason)
{
    return io_fail_at(reader->ctx, CN_ERR_IMPORT_CORRUPT, offset, reason);
}

// NOLINTBEGIN(readability-non-const-parameter): fetch refills buf through the reader
void io_thrift_reader_init(struct io_thrift_reader *reader, struct run_ctx *ctx, io_thrift_fetch *fetch,
                           void *fetch_ctx, uint64_t begin, uint64_t end, uint8_t *buf, uint32_t buf_cap)
// NOLINTEND(readability-non-const-parameter)
{
    CN_ASSERT(buf_cap >= 16 && begin <= end);
    *reader = (struct io_thrift_reader){.ctx = ctx,
                                        .fetch = fetch,
                                        .fetch_ctx = fetch_ctx,
                                        .buf = buf,
                                        .buf_cap = buf_cap,
                                        .buf_start = begin,
                                        .pos = begin,
                                        .end = end};
}

uint64_t io_thrift_pos(const struct io_thrift_reader *reader)
{
    return reader->pos;
}

/* Makes [pos, pos + n) readable in buf, n at most 16. */
static cn_status thrift_need(struct io_thrift_reader *reader, uint32_t n)
{
    if (n > reader->end - reader->pos) return thrift_corrupt(reader, reader->pos, "thrift value past its end");
    if (reader->pos + n <= reader->buf_start + reader->buf_len) return CN_OK;
    uint64_t left = reader->end - reader->pos;
    uint32_t want = left < reader->buf_cap ? (uint32_t)left : reader->buf_cap;
    reader->buf_start = reader->pos;
    reader->buf_len = 0;
    while (reader->buf_len < want) {
        uint32_t got = 0;
        cn_status status = reader->fetch(reader->fetch_ctx, reader->buf_start + reader->buf_len,
                                         reader->buf + reader->buf_len, want - reader->buf_len, &got);
        if (status == CN_EOF || (status == CN_OK && got == 0))
            return thrift_corrupt(reader, reader->buf_start + reader->buf_len, "source shorter than its metadata");
        CN_TRY(status);
        reader->buf_len += got;
    }
    return CN_OK;
}

static cn_status thrift_byte(struct io_thrift_reader *reader, uint8_t *out)
{
    CN_TRY(thrift_need(reader, 1));
    *out = reader->buf[reader->pos - reader->buf_start];
    reader->pos++;
    return CN_OK;
}

/* An unsigned varint of at most bits bits. */
static cn_status thrift_varint(struct io_thrift_reader *reader, uint32_t bits, uint64_t *out)
{
    uint64_t start = reader->pos;
    uint64_t value = 0;
    for (uint32_t shift = 0;; shift += 7) {
        if (shift >= bits) return thrift_corrupt(reader, start, "thrift varint too long");
        uint8_t byte = 0;
        CN_TRY(thrift_byte(reader, &byte));
        uint64_t part = byte & 0x7Fu;
        if (bits - shift < 7 && part >> (bits - shift) != 0)
            return thrift_corrupt(reader, start, "thrift varint out of range");
        value |= part << shift;
        if ((byte & 0x80u) == 0) break;
    }
    *out = value;
    return CN_OK;
}

static int64_t zigzag_decode(uint64_t value)
{
    return (int64_t)(value >> 1) ^ -(int64_t)(value & 1);
}

static cn_status thrift_count(struct io_thrift_reader *reader, uint64_t start, uint64_t count)
{
    // Every element takes at least one byte, so a count above the bytes left is a lie.
    if (count > reader->end - reader->pos) return thrift_corrupt(reader, start, "thrift count past its end");
    return CN_OK;
}

static bool thrift_type_valid(uint8_t type)
{
    return type >= IO_THRIFT_TRUE && type <= IO_THRIFT_STRUCT;
}

static cn_status thrift_enter(struct io_thrift_reader *reader, uint64_t start)
{
    if (reader->depth == IO_THRIFT_DEPTH_MAX) return thrift_corrupt(reader, start, "thrift nesting deeper than 64");
    reader->depth++;
    reader->last_id[reader->depth] = 0;
    return CN_OK;
}

cn_status io_thrift_struct_begin(struct io_thrift_reader *reader)
{
    return thrift_enter(reader, reader->pos);
}

static cn_status thrift_field_header(struct io_thrift_reader *reader, int16_t *last_id, int16_t *id, uint8_t *type)
{
    uint64_t start = reader->pos;
    uint8_t byte = 0;
    CN_TRY(thrift_byte(reader, &byte));
    *type = byte & 0x0Fu;
    *id = 0;
    if (*type == IO_THRIFT_STOP) return byte == 0 ? CN_OK : thrift_corrupt(reader, start, "thrift stop with a delta");
    if (!thrift_type_valid(*type)) return thrift_corrupt(reader, start, "thrift field of unknown type");
    if (byte >> 4 != 0) {
        int32_t next = *last_id + (byte >> 4);
        if (next > INT16_MAX) return thrift_corrupt(reader, start, "thrift field id out of range");
        *id = (int16_t)next;
    } else {
        uint64_t raw = 0;
        CN_TRY(thrift_varint(reader, 16, &raw));
        *id = (int16_t)zigzag_decode(raw);
    }
    *last_id = *id;
    return CN_OK;
}

cn_status io_thrift_field(struct io_thrift_reader *reader, int16_t *id, uint8_t *type)
{
    CN_ASSERT(reader->depth > 0);
    CN_TRY(thrift_field_header(reader, &reader->last_id[reader->depth], id, type));
    if (*type == IO_THRIFT_STOP) reader->depth--;
    return CN_OK;
}

static cn_status thrift_expect(struct io_thrift_reader *reader, bool expected)
{
    return expected ? CN_OK : thrift_corrupt(reader, reader->pos, "thrift field of an unexpected type");
}

cn_status io_thrift_bool(struct io_thrift_reader *reader, uint8_t type, bool *out)
{
    CN_TRY(thrift_expect(reader, type == IO_THRIFT_TRUE || type == IO_THRIFT_FALSE));
    *out = type == IO_THRIFT_TRUE;
    return CN_OK;
}

cn_status io_thrift_i64(struct io_thrift_reader *reader, uint8_t type, int64_t *out)
{
    if (type == IO_THRIFT_BYTE) {
        uint8_t byte = 0;
        CN_TRY(thrift_byte(reader, &byte));
        *out = byte >= 0x80 ? (int64_t)byte - 256 : (int64_t)byte;
        return CN_OK;
    }
    CN_TRY(thrift_expect(reader, type == IO_THRIFT_I16 || type == IO_THRIFT_I32 || type == IO_THRIFT_I64));
    uint64_t raw = 0;
    CN_TRY(thrift_varint(reader, type == IO_THRIFT_I16 ? 16 : type == IO_THRIFT_I32 ? 32 : 64, &raw));
    *out = zigzag_decode(raw);
    return CN_OK;
}

cn_status io_thrift_i32(struct io_thrift_reader *reader, uint8_t type, int32_t *out)
{
    CN_TRY(thrift_expect(reader, type != IO_THRIFT_I64));
    int64_t value = 0;
    CN_TRY(io_thrift_i64(reader, type, &value));
    *out = (int32_t)value;
    return CN_OK;
}

cn_status io_thrift_double(struct io_thrift_reader *reader, uint8_t type, double *out)
{
    CN_TRY(thrift_expect(reader, type == IO_THRIFT_DOUBLE));
    CN_TRY(thrift_need(reader, 8));
    uint64_t bits = 0;
    for (uint32_t i = 0; i < 8; i++) bits |= (uint64_t)reader->buf[reader->pos - reader->buf_start + i] << (8 * i);
    reader->pos += 8;
    memcpy(out, &bits, sizeof(bits));
    return CN_OK;
}

cn_status io_thrift_binary(struct io_thrift_reader *reader, uint8_t type, uint64_t *off, uint32_t *len)
{
    CN_TRY(thrift_expect(reader, type == IO_THRIFT_BINARY));
    uint64_t start = reader->pos;
    uint64_t length = 0;
    CN_TRY(thrift_varint(reader, 32, &length));
    if (length > reader->end - reader->pos) return thrift_corrupt(reader, start, "thrift binary past its end");
    *off = reader->pos;
    *len = (uint32_t)length;
    reader->pos += length;
    return CN_OK;
}

/* A list or set header after its type. */
static cn_status thrift_list_header(struct io_thrift_reader *reader, uint8_t *elem_type, uint32_t *count)
{
    uint64_t start = reader->pos;
    uint8_t byte = 0;
    CN_TRY(thrift_byte(reader, &byte));
    *elem_type = byte & 0x0Fu;
    uint64_t size = byte >> 4;
    if (size == 15) CN_TRY(thrift_varint(reader, 32, &size));
    if (!thrift_type_valid(*elem_type)) return thrift_corrupt(reader, start, "thrift list of unknown type");
    CN_TRY(thrift_count(reader, start, size));
    *count = (uint32_t)size;
    return CN_OK;
}

cn_status io_thrift_list(struct io_thrift_reader *reader, uint8_t type, uint8_t *elem_type, uint32_t *count)
{
    CN_TRY(thrift_expect(reader, type == IO_THRIFT_LIST || type == IO_THRIFT_SET));
    uint64_t start = reader->pos;
    CN_TRY(thrift_list_header(reader, elem_type, count));
    return thrift_enter(reader, start);
}

void io_thrift_list_end(struct io_thrift_reader *reader)
{
    CN_ASSERT(reader->depth > 0);
    reader->depth--;
}

/* A value with no nested values; element: inside a list or map, where a bool takes one byte. */
static cn_status thrift_skip_scalar(struct io_thrift_reader *reader, uint8_t type, bool element)
{
    uint64_t ignored = 0;
    uint8_t byte = 0;
    switch (type) {
    case IO_THRIFT_TRUE:
    case IO_THRIFT_FALSE:
        if (!element) return CN_OK;
        CN_TRY(thrift_byte(reader, &byte));
        return byte <= 2 ? CN_OK : thrift_corrupt(reader, reader->pos - 1, "thrift bool element out of range");
    case IO_THRIFT_BYTE: return thrift_byte(reader, &byte);
    case IO_THRIFT_I16: return thrift_varint(reader, 16, &ignored);
    case IO_THRIFT_I32: return thrift_varint(reader, 32, &ignored);
    case IO_THRIFT_I64: return thrift_varint(reader, 64, &ignored);
    case IO_THRIFT_DOUBLE:
        CN_TRY(thrift_need(reader, 8));
        reader->pos += 8;
        return CN_OK;
    case IO_THRIFT_BINARY: {
        uint32_t len = 0;
        return io_thrift_binary(reader, type, &ignored, &len);
    }
    default: return thrift_corrupt(reader, reader->pos, "thrift value of unknown type");
    }
}

struct skip_frame {
    uint64_t left; /* list elements, or map keys and values together */
    uint8_t kind;
    uint8_t elem_type;
    uint8_t value_type;
    int16_t last_id;
};

cn_status io_thrift_skip(struct io_thrift_reader *reader, uint8_t type)
{
    struct skip_frame frames[IO_THRIFT_DEPTH_MAX];
    uint32_t n = 0;
    bool element = false;
    for (;;) {
        if (type == IO_THRIFT_STRUCT || type == IO_THRIFT_LIST || type == IO_THRIFT_SET || type == IO_THRIFT_MAP) {
            uint64_t start = reader->pos;
            if (reader->depth + n >= IO_THRIFT_DEPTH_MAX)
                return thrift_corrupt(reader, start, "thrift nesting deeper than 64");
            struct skip_frame frame = {.kind = type};
            if (type == IO_THRIFT_MAP) {
                uint64_t size = 0;
                CN_TRY(thrift_varint(reader, 32, &size));
                if (size > 0) {
                    uint8_t kinds = 0;
                    CN_TRY(thrift_byte(reader, &kinds));
                    frame.elem_type = kinds >> 4;
                    frame.value_type = kinds & 0x0Fu;
                    if (!thrift_type_valid(frame.elem_type) || !thrift_type_valid(frame.value_type))
                        return thrift_corrupt(reader, start, "thrift map of unknown type");
                }
                CN_TRY(thrift_count(reader, start, 2 * size));
                frame.left = 2 * size;
            } else if (type != IO_THRIFT_STRUCT) {
                uint32_t count = 0;
                CN_TRY(thrift_list_header(reader, &frame.elem_type, &count));
                frame.left = count;
            }
            frames[n++] = frame;
        } else {
            CN_TRY(thrift_skip_scalar(reader, type, element));
        }
        // The next value to skip, closing every frame that has none left.
        for (;;) {
            if (n == 0) return CN_OK;
            struct skip_frame *top = &frames[n - 1];
            if (top->kind == IO_THRIFT_STRUCT) {
                int16_t id = 0;
                CN_TRY(thrift_field_header(reader, &top->last_id, &id, &type));
                if (type == IO_THRIFT_STOP) {
                    n--;
                    continue;
                }
                element = false;
                break;
            }
            if (top->left == 0) {
                n--;
                continue;
            }
            top->left--;
            // A map alternates key (odd count left) and value.
            type = top->kind == IO_THRIFT_MAP && top->left % 2 == 0 ? top->value_type : top->elem_type;
            element = true;
            break;
        }
    }
}

void io_thrift_writer_init(struct io_thrift_writer *writer, struct io_sink *sink)
{
    *writer = (struct io_thrift_writer){.sink = sink};
}

cn_status io_thrift_write_flush(struct io_thrift_writer *writer)
{
    if (writer->len == 0) return CN_OK;
    uint32_t len = writer->len;
    writer->len = 0;
    writer->written += len;
    return writer->sink->write(writer->sink->ctx, writer->buf, len);
}

static cn_status write_bytes(struct io_thrift_writer *writer, const uint8_t *bytes, uint32_t n)
{
    if (n > sizeof(writer->buf) - writer->len) {
        CN_TRY(io_thrift_write_flush(writer));
        if (n > sizeof(writer->buf)) {
            writer->written += n;
            return writer->sink->write(writer->sink->ctx, bytes, n);
        }
    }
    memcpy(writer->buf + writer->len, bytes, n);
    writer->len += n;
    return CN_OK;
}

static cn_status write_byte(struct io_thrift_writer *writer, uint8_t byte)
{
    return write_bytes(writer, &byte, 1);
}

static cn_status write_varint(struct io_thrift_writer *writer, uint64_t value)
{
    uint8_t bytes[10];
    uint32_t n = 0;
    do {
        uint8_t low = (uint8_t)(value & 0x7Fu);
        value >>= 7;
        bytes[n++] = value != 0 ? (uint8_t)(low | 0x80u) : low;
    } while (value != 0);
    return write_bytes(writer, bytes, n);
}

static uint64_t zigzag_encode(int64_t value)
{
    return ((uint64_t)value << 1) ^ (0 - ((uint64_t)value >> 63));
}

cn_status io_thrift_write_struct_begin(struct io_thrift_writer *writer)
{
    CN_ASSERT(writer->depth < IO_THRIFT_DEPTH_MAX);
    writer->depth++;
    writer->last_id[writer->depth] = 0;
    return CN_OK;
}

cn_status io_thrift_write_struct_end(struct io_thrift_writer *writer)
{
    CN_ASSERT(writer->depth > 0);
    writer->depth--;
    return write_byte(writer, IO_THRIFT_STOP);
}

cn_status io_thrift_write_field(struct io_thrift_writer *writer, int16_t id, uint8_t type)
{
    CN_ASSERT(writer->depth > 0 && type != IO_THRIFT_STOP && type <= IO_THRIFT_STRUCT);
    int16_t *last = &writer->last_id[writer->depth];
    int32_t delta = id - *last;
    *last = id;
    if (delta > 0 && delta <= 15) return write_byte(writer, (uint8_t)(delta << 4 | type));
    CN_TRY(write_byte(writer, type));
    return write_varint(writer, zigzag_encode(id));
}

cn_status io_thrift_write_bool_field(struct io_thrift_writer *writer, int16_t id, bool value)
{
    return io_thrift_write_field(writer, id, value ? IO_THRIFT_TRUE : IO_THRIFT_FALSE);
}

cn_status io_thrift_write_i32(struct io_thrift_writer *writer, int32_t value)
{
    return write_varint(writer, zigzag_encode(value) & UINT32_MAX);
}

cn_status io_thrift_write_i64(struct io_thrift_writer *writer, int64_t value)
{
    return write_varint(writer, zigzag_encode(value));
}

cn_status io_thrift_write_double(struct io_thrift_writer *writer, double value)
{
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    uint8_t bytes[8];
    for (uint32_t i = 0; i < 8; i++) bytes[i] = (uint8_t)(bits >> (8 * i));
    return write_bytes(writer, bytes, 8);
}

cn_status io_thrift_write_binary(struct io_thrift_writer *writer, cn_slice bytes)
{
    CN_ASSERT(bytes.len <= UINT32_MAX);
    CN_TRY(write_varint(writer, bytes.len));
    return write_bytes(writer, bytes.ptr, (uint32_t)bytes.len);
}

cn_status io_thrift_write_list(struct io_thrift_writer *writer, uint8_t elem_type, uint32_t count)
{
    if (count < 15) return write_byte(writer, (uint8_t)(count << 4 | elem_type));
    CN_TRY(write_byte(writer, (uint8_t)(0xF0u | elem_type)));
    return write_varint(writer, count);
}
