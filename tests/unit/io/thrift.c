/* The Thrift compact reader and writer: what the writer emits reads back value for value, forms other writers emit read
 * too, and each bound refuses its input alone, with the offset. */
#include "io_test.h"
#include "io_thrift.h"

struct thrift_bytes {
    uint8_t bytes[4096];
    uint32_t len;
    uint32_t fetch_max; /* a short source: fetch gives at most this many bytes past offset 0 */
};

static cn_status bytes_write(void *ctx, const uint8_t *src, uint32_t n)
{
    struct thrift_bytes *out = ctx;
    if (n > sizeof(out->bytes) - out->len) return CN_ERR_INTERNAL;
    memcpy(out->bytes + out->len, src, n);
    out->len += n;
    return CN_OK;
}

// cppcheck-suppress constParameterCallback ; io_thrift_fetch fixes the signature
static cn_status bytes_fetch(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct thrift_bytes *input = ctx;
    uint32_t end = input->fetch_max != 0 ? input->fetch_max : input->len;
    *n = 0;
    if (off >= end) return CN_EOF;
    *n = end - off < cap ? end - (uint32_t)off : cap;
    memcpy(dst, input->bytes + off, *n);
    return CN_OK;
}

static uint8_t g_buf[16];
static struct base_error g_error;
static struct run_ctx g_ctx = {.error = &g_error};

static void reader_on(struct io_thrift_reader *reader, struct thrift_bytes *input)
{
    io_thrift_reader_init(reader, &g_ctx, bytes_fetch, input, 0, input->len, g_buf, sizeof(g_buf));
}

/* Skips one struct from offset 0 and expects code, at position when code is an error. */
static bool skip_gives(struct thrift_bytes *input, cn_status code, uint64_t position)
{
    struct io_thrift_reader reader;
    reader_on(&reader, input);
    cn_status status = io_thrift_skip(&reader, IO_THRIFT_STRUCT);
    bool ok = status == code && (code == CN_OK ? io_thrift_pos(&reader) == input->len : g_error.position == position);
    if (!ok) printf("  got %u at %llu (%s)\n", status, (unsigned long long)g_error.position, g_error.message);
    return ok;
}

CN_TEST(u_io_thrift)
{
    static struct thrift_bytes out = {0};
    struct io_sink sink = {.write = bytes_write, .ctx = &out};
    struct io_thrift_writer writer;
    io_thrift_writer_init(&writer, &sink);
    static const uint8_t name[300] = {'n', 'a', 'm', 'e'};
    CN_CHECK(io_thrift_write_struct_begin(&writer) == CN_OK);
    CN_CHECK(io_thrift_write_field(&writer, 1, IO_THRIFT_I32) == CN_OK);
    CN_CHECK(io_thrift_write_i32(&writer, INT32_MIN) == CN_OK);
    CN_CHECK(io_thrift_write_field(&writer, 200, IO_THRIFT_I64) == CN_OK); // a jump beyond the 4-bit delta
    CN_CHECK(io_thrift_write_i64(&writer, INT64_MAX) == CN_OK);
    CN_CHECK(io_thrift_write_bool_field(&writer, 201, true) == CN_OK);
    CN_CHECK(io_thrift_write_field(&writer, 202, IO_THRIFT_BINARY) == CN_OK);
    CN_CHECK(io_thrift_write_binary(&writer, (cn_slice){name, sizeof(name)}) == CN_OK);
    CN_CHECK(io_thrift_write_field(&writer, 203, IO_THRIFT_LIST) == CN_OK);
    CN_CHECK(io_thrift_write_list(&writer, IO_THRIFT_STRUCT, 20) == CN_OK);
    for (int32_t i = 0; i < 20; i++) {
        CN_CHECK(io_thrift_write_struct_begin(&writer) == CN_OK);
        CN_CHECK(io_thrift_write_field(&writer, 1, IO_THRIFT_DOUBLE) == CN_OK);
        CN_CHECK(io_thrift_write_double(&writer, i * 0.5) == CN_OK);
        CN_CHECK(io_thrift_write_struct_end(&writer) == CN_OK);
    }
    CN_CHECK(io_thrift_write_field(&writer, -3, IO_THRIFT_I32) == CN_OK); // a negative id goes back
    CN_CHECK(io_thrift_write_i32(&writer, -1) == CN_OK);
    CN_CHECK(io_thrift_write_struct_end(&writer) == CN_OK);
    CN_CHECK(io_thrift_write_flush(&writer) == CN_OK && writer.written == out.len);

    struct io_thrift_reader reader;
    reader_on(&reader, &out);
    int16_t id = 0;
    uint8_t type = 0;
    int32_t i32 = 0;
    int64_t i64 = 0;
    bool flag = false;
    uint64_t off = 0;
    uint32_t len = 0;
    CN_CHECK(io_thrift_struct_begin(&reader) == CN_OK);
    CN_CHECK(io_thrift_field(&reader, &id, &type) == CN_OK && id == 1);
    CN_CHECK(io_thrift_i32(&reader, type, &i32) == CN_OK && i32 == INT32_MIN);
    CN_CHECK(io_thrift_field(&reader, &id, &type) == CN_OK && id == 200);
    CN_CHECK(io_thrift_i32(&reader, type, &i32) == CN_ERR_IMPORT_CORRUPT); // an i64 is not read as an i32
    CN_CHECK(io_thrift_i64(&reader, type, &i64) == CN_OK && i64 == INT64_MAX);
    CN_CHECK(io_thrift_field(&reader, &id, &type) == CN_OK && id == 201);
    CN_CHECK(io_thrift_bool(&reader, type, &flag) == CN_OK && flag);
    CN_CHECK(io_thrift_field(&reader, &id, &type) == CN_OK && id == 202);
    CN_CHECK(io_thrift_binary(&reader, type, &off, &len) == CN_OK && len == sizeof(name));
    CN_CHECK(memcmp(out.bytes + off, name, sizeof(name)) == 0);
    CN_CHECK(io_thrift_field(&reader, &id, &type) == CN_OK && id == 203);
    uint8_t elem = 0;
    uint32_t count = 0;
    CN_CHECK(io_thrift_list(&reader, type, &elem, &count) == CN_OK && elem == IO_THRIFT_STRUCT && count == 20);
    for (uint32_t i = 0; i < count; i++) {
        double value = 0;
        CN_CHECK(io_thrift_struct_begin(&reader) == CN_OK);
        CN_CHECK(io_thrift_field(&reader, &id, &type) == CN_OK && id == 1);
        CN_CHECK(io_thrift_double(&reader, type, &value) == CN_OK && value == i * 0.5);
        CN_CHECK(io_thrift_field(&reader, &id, &type) == CN_OK && type == IO_THRIFT_STOP);
    }
    io_thrift_list_end(&reader);
    CN_CHECK(io_thrift_field(&reader, &id, &type) == CN_OK && id == -3);
    CN_CHECK(io_thrift_skip(&reader, type) == CN_OK);
    CN_CHECK(io_thrift_field(&reader, &id, &type) == CN_OK && type == IO_THRIFT_STOP);
    CN_CHECK(reader.depth == 0 && io_thrift_pos(&reader) == out.len);
    CN_CHECK(skip_gives(&out, CN_OK, 0));

    // Other writers' forms: a varint not in its shortest form, a set, a map with bool values, a bool list.
    static struct thrift_bytes other = {.bytes = {0x15, 0x82, 0x80, 0x00, 0x1A, 0x21, 0x01, 0x02, 0x1B, 0x01,
                                                  0x81, 0x01, 0x78, 0x01, 0x19, 0x31, 0x01, 0x02, 0x00, 0x00},
                                        .len = 20};
    reader_on(&reader, &other);
    CN_CHECK(io_thrift_struct_begin(&reader) == CN_OK);
    CN_CHECK(io_thrift_field(&reader, &id, &type) == CN_OK && io_thrift_i32(&reader, type, &i32) == CN_OK && i32 == 1);
    CN_CHECK(skip_gives(&other, CN_OK, 0));

    // Each bound alone. Nesting: 64 structs read, 65 refused at the 65th.
    static struct thrift_bytes deep = {0};
    for (uint32_t i = 0; i < 64; i++) deep.bytes[deep.len++] = 0x1C; // field 1, a struct
    for (uint32_t i = 0; i < 65; i++) deep.bytes[deep.len++] = 0x00;
    CN_CHECK(skip_gives(&deep, CN_ERR_IMPORT_CORRUPT, 64));
    CN_CHECK(strcmp(g_error.message, "thrift nesting deeper than 64 at byte 64") == 0);
    deep.len = 0;
    for (uint32_t i = 0; i < 63; i++) deep.bytes[deep.len++] = 0x1C;
    for (uint32_t i = 0; i < 64; i++) deep.bytes[deep.len++] = 0x00;
    CN_CHECK(skip_gives(&deep, CN_OK, 0));
    // A list count above the bytes left, a binary past the end, an i32 varint out of range, a varint too long.
    static struct thrift_bytes lie = {.bytes = {0x19, 0xF5, 0x05, 0x00}, .len = 4};
    CN_CHECK(skip_gives(&lie, CN_ERR_IMPORT_CORRUPT, 1));
    static struct thrift_bytes past = {.bytes = {0x18, 0x05, 'a', 'b', 0x00}, .len = 5};
    CN_CHECK(skip_gives(&past, CN_ERR_IMPORT_CORRUPT, 1));
    static struct thrift_bytes wide = {.bytes = {0x15, 0xFF, 0xFF, 0xFF, 0xFF, 0x1F, 0x00}, .len = 7};
    CN_CHECK(skip_gives(&wide, CN_ERR_IMPORT_CORRUPT, 1));
    static struct thrift_bytes endless = {.bytes = {0x16}, .len = 12};
    memset(endless.bytes + 1, 0x80, 11);
    CN_CHECK(skip_gives(&endless, CN_ERR_IMPORT_CORRUPT, 1));
    // An unknown type, a stop with a delta, a struct cut short, a source shorter than the range it was given.
    static struct thrift_bytes unknown = {.bytes = {0x1D, 0x00}, .len = 2};
    CN_CHECK(skip_gives(&unknown, CN_ERR_IMPORT_CORRUPT, 0));
    static struct thrift_bytes stop = {.bytes = {0x10}, .len = 1};
    CN_CHECK(skip_gives(&stop, CN_ERR_IMPORT_CORRUPT, 0));
    static struct thrift_bytes cut = {.bytes = {0x15, 0x02}, .len = 2};
    CN_CHECK(skip_gives(&cut, CN_ERR_IMPORT_CORRUPT, 2));
    static struct thrift_bytes shorter = {.bytes = {0x15, 0x02, 0x00}, .len = 3, .fetch_max = 2};
    CN_CHECK(skip_gives(&shorter, CN_ERR_IMPORT_CORRUPT, 2));
    CN_CHECK(strcmp(g_error.message, "source shorter than its metadata at byte 2") == 0);
}
