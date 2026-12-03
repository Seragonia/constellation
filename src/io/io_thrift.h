/* Thrift compact protocol, the encoding of Parquet's footer and page headers. The reader pulls one value at a time from
 * a byte range of a seekable source and checks every length, count and nesting depth against the bytes left; the
 * caller walks known structs and skips the rest. The writer emits the same encoding through a sink. */
#ifndef CN_IO_THRIFT_H
#define CN_IO_THRIFT_H

#include "io_internal.h"

enum io_thrift_type : uint8_t {
    IO_THRIFT_STOP = 0,
    IO_THRIFT_TRUE = 1,
    IO_THRIFT_FALSE = 2,
    IO_THRIFT_BYTE = 3,
    IO_THRIFT_I16 = 4,
    IO_THRIFT_I32 = 5,
    IO_THRIFT_I64 = 6,
    IO_THRIFT_DOUBLE = 7,
    IO_THRIFT_BINARY = 8,
    IO_THRIFT_LIST = 9,
    IO_THRIFT_SET = 10,
    IO_THRIFT_MAP = 11,
    IO_THRIFT_STRUCT = 12,
};

/* Reads at offsets of the source, like io_source.read_at. */
typedef cn_status io_thrift_fetch(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n);

struct io_thrift_reader {
    struct run_ctx *ctx;
    io_thrift_fetch *fetch;
    void *fetch_ctx;
    uint8_t *buf; /* the caller's, refilled from the source */
    uint32_t buf_cap;
    uint32_t buf_len;
    uint64_t buf_start; /* source offset of buf[0] */
    uint64_t pos;
    uint64_t end;
    uint32_t depth; /* open structs and containers */
    int16_t last_id[IO_THRIFT_DEPTH_MAX + 1];
};

/* Values of [begin, end) of the source, read into buf (at least 16 bytes). */
void io_thrift_reader_init(struct io_thrift_reader *reader, struct run_ctx *ctx, io_thrift_fetch *fetch,
                           void *fetch_ctx, uint64_t begin, uint64_t end, uint8_t *buf, uint32_t buf_cap);
/* Enters a struct value, the outermost too; the next io_thrift_field reads its first field. */
cn_status io_thrift_struct_begin(struct io_thrift_reader *reader);
/* The next field of the open struct: IO_THRIFT_STOP closes it. A bool field's value is its type. */
cn_status io_thrift_field(struct io_thrift_reader *reader, int16_t *id, uint8_t *type);
cn_status io_thrift_bool(struct io_thrift_reader *reader, uint8_t type, bool *out);
cn_status io_thrift_i32(struct io_thrift_reader *reader, uint8_t type, int32_t *out);
cn_status io_thrift_i64(struct io_thrift_reader *reader, uint8_t type, int64_t *out);
cn_status io_thrift_double(struct io_thrift_reader *reader, uint8_t type, double *out);
/* The value's source offset and length; the bytes are skipped, the caller fetches them when it needs them. */
cn_status io_thrift_binary(struct io_thrift_reader *reader, uint8_t type, uint64_t *off, uint32_t *len);
/* A list or set header; the caller reads count elements, then calls io_thrift_list_end. */
cn_status io_thrift_list(struct io_thrift_reader *reader, uint8_t type, uint8_t *elem_type, uint32_t *count);
void io_thrift_list_end(struct io_thrift_reader *reader);
/* Skips a value of any type, nested containers included, with an explicit stack. */
cn_status io_thrift_skip(struct io_thrift_reader *reader, uint8_t type);
uint64_t io_thrift_pos(const struct io_thrift_reader *reader);

struct io_thrift_writer {
    struct io_sink *sink;
    uint64_t written;
    uint32_t len;
    uint32_t depth;
    int16_t last_id[IO_THRIFT_DEPTH_MAX + 1];
    uint8_t buf[256];
};

void io_thrift_writer_init(struct io_thrift_writer *writer, struct io_sink *sink);
/* Every struct, the outermost too, opens with begin and closes with end. */
cn_status io_thrift_write_struct_begin(struct io_thrift_writer *writer);
cn_status io_thrift_write_struct_end(struct io_thrift_writer *writer);
cn_status io_thrift_write_field(struct io_thrift_writer *writer, int16_t id, uint8_t type);
cn_status io_thrift_write_bool_field(struct io_thrift_writer *writer, int16_t id, bool value);
cn_status io_thrift_write_i32(struct io_thrift_writer *writer, int32_t value);
cn_status io_thrift_write_i64(struct io_thrift_writer *writer, int64_t value);
cn_status io_thrift_write_double(struct io_thrift_writer *writer, double value);
cn_status io_thrift_write_binary(struct io_thrift_writer *writer, cn_slice bytes);
cn_status io_thrift_write_list(struct io_thrift_writer *writer, uint8_t elem_type, uint32_t count);
/* Writes what is buffered to the sink. */
cn_status io_thrift_write_flush(struct io_thrift_writer *writer);

#endif
