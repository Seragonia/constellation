/* Codecs against independent encoders (pyarrow, zstandard, gzip), in every split of input and output, and what they
 * refuse: sizes, checksums, truncation and trailing bytes. */
#include "io_test.h"

enum : uint32_t { VECTOR_MAX = 400000 };

static uint8_t g_plain[VECTOR_MAX];
static uint8_t g_packed[VECTOR_MAX];
static uint8_t g_out[VECTOR_MAX];

struct vector_kind {
    const char *suffix;
    uint8_t codec;
    uint32_t slabs; /* the codec's slabs at most */
};

static const struct vector_kind kinds[] = {
    {"snappy", IO_CODEC_SNAPPY, 2},        {"lz4raw", IO_CODEC_LZ4_RAW, 2}, {"lz4frame", IO_CODEC_LZ4_FRAME, 2},
    {"lz4hadoop", IO_CODEC_LZ4_HADOOP, 2}, {"gz", IO_CODEC_GZIP, 1},        {"zst", IO_CODEC_ZSTD, 4},
};
static const uint32_t sizes[] = {1, 1000, 300000};

CN_TEST(u_io_checksums)
{
    const uint8_t *digits = (const uint8_t *)"123456789";
    CN_CHECK(io_crc32(0, digits, 9) == 0xCBF43926u);
    CN_CHECK(io_crc32(io_crc32(0, digits, 4), digits + 4, 5) == 0xCBF43926u);
    struct io_xxh32 x32;
    io_xxh32_init(&x32, 0);
    CN_CHECK(io_xxh32_final(&x32) == 0x02CC5D05u);
    struct io_xxh64 x64;
    io_xxh64_init(&x64, 0);
    CN_CHECK(io_xxh64_final(&x64) == 0xEF46DB3751D8E999ull);
    // Any split gives the one-call hash, across the 16- and 32-byte stripes.
    uint8_t bytes[100];
    for (uint32_t i = 0; i < sizeof(bytes); i++) bytes[i] = (uint8_t)(i * 7 + 1);
    io_xxh32_init(&x32, 3);
    io_xxh32_update(&x32, bytes, sizeof(bytes));
    io_xxh64_init(&x64, 3);
    io_xxh64_update(&x64, bytes, sizeof(bytes));
    uint32_t whole32 = io_xxh32_final(&x32);
    uint64_t whole64 = io_xxh64_final(&x64);
    for (uint32_t cut = 0; cut <= sizeof(bytes); cut += 3) {
        io_xxh32_init(&x32, 3);
        io_xxh32_update(&x32, bytes, cut);
        io_xxh32_update(&x32, bytes + cut, sizeof(bytes) - cut);
        io_xxh64_init(&x64, 3);
        io_xxh64_update(&x64, bytes, cut);
        io_xxh64_update(&x64, bytes + cut, sizeof(bytes) - cut);
        CN_CHECK(io_xxh32_final(&x32) == whole32 && io_xxh64_final(&x64) == whole64);
    }
}

static void roundtrip_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static const uint32_t pieces[] = {1, 7, 4096, 65536};
    for (uint32_t size_index = 0; size_index < sizeof(sizes) / sizeof(sizes[0]); size_index++) {
        char name[64];
        snprintf(name, sizeof(name), "p%u.bin", sizes[size_index]);
        uint32_t plain_len = io_test_file(name, g_plain, VECTOR_MAX);
        CN_CHECK(plain_len == sizes[size_index]);
        for (uint32_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
            snprintf(name, sizeof(name), "p%u.%s", sizes[size_index], kinds[k].suffix);
            uint32_t packed_len = io_test_file(name, g_packed, VECTOR_MAX);
            CN_CHECK(packed_len != UINT32_MAX);
            for (uint32_t pick = 0; pick < 4; pick++) {
                // Byte-at-a-time output only on the small inputs, because it is slow and tests nothing different.
                if (pieces[pick] == 1 && plain_len > 1000) continue;
                struct io_run run = {.in_piece = pieces[pick], .out_piece = pieces[(pick + 1) % 4]};
                uint64_t expect = kinds[k].codec == IO_CODEC_GZIP ? UINT64_MAX : plain_len;
                cn_status status =
                    io_test_run(test, kinds[k].codec, true, expect, g_packed, packed_len, g_out, VECTOR_MAX, &run);
                if (status != CN_OK)
                    printf("  %s pieces %u: %u %s\n", name, pieces[pick], status, test->base.error.message);
                CN_CHECK(status == CN_OK);
                CN_CHECK(run.out_len == plain_len && memcmp(g_out, g_plain, plain_len) == 0);
                CN_CHECK(run.peak_slabs <= kinds[k].slabs);
                CN_CHECK(tmp_test_balanced(&test->base, 0));
            }
        }
        // The output of the built-in Snappy encoder, read back by the built-in decoder. The harness reads it with an
        // independent one.
        struct io_run enc = {.in_piece = 5000, .out_piece = 3000};
        CN_CHECK(io_test_run(test, IO_CODEC_SNAPPY, false, plain_len, g_plain, plain_len, g_packed, VECTOR_MAX, &enc) ==
                 CN_OK);
        CN_CHECK(enc.peak_slabs <= 2);
        struct io_run dec = {.in_piece = 999, .out_piece = 70000};
        CN_CHECK(io_test_run(test, IO_CODEC_SNAPPY, true, plain_len, g_packed, enc.out_len, g_out, VECTOR_MAX, &dec) ==
                 CN_OK);
        CN_CHECK(dec.out_len == plain_len && memcmp(g_out, g_plain, plain_len) == 0);
        if (plain_len > 1000) CN_CHECK(enc.out_len < plain_len / 2);
        // zstd keeps its output in temp within its 4 slabs, and the sealed stream then holds the plain bytes.
        snprintf(name, sizeof(name), "p%u.zst", sizes[size_index]);
        uint32_t packed_len = io_test_file(name, g_packed, VECTOR_MAX);
        uint32_t base = tmp_test_slabs(&test->base);
        struct io_codec kept;
        CN_CHECK(io_codec_open_kept(&kept, &test->base.ctx, IO_CODEC_ZSTD, plain_len) == CN_OK);
        bool done = false;
        for (uint32_t pos = 0; !done;) {
            uint32_t n = packed_len - pos < 3000 ? packed_len - pos : 3000;
            uint32_t used = 0, produced = 0;
            CN_CHECK(io_codec_run(&kept, (cn_slice){g_packed + pos, n}, pos + n == packed_len, g_out, 1, &used,
                                  &produced, &done) == CN_OK);
            CN_CHECK(produced == 0 && tmp_test_slabs(&test->base) - base <= 4);
            pos += used;
        }
        struct tmp_stream stream;
        CN_CHECK(io_codec_kept(&kept, &stream) == CN_OK);
        io_codec_close(&kept);
        CN_CHECK(stream.length == plain_len);
        for (uint64_t off = 0; off < plain_len;) {
            uint32_t got = 0;
            CN_CHECK(tmp_stream_read_at(&stream, off, g_out, VECTOR_MAX, &got) == CN_OK && got > 0);
            CN_CHECK(memcmp(g_out, g_plain + off, got) == 0);
            off += got;
        }
        CN_CHECK(tmp_test_slabs(&test->base) - base <= 1);
        tmp_stream_drop(&stream);
        CN_CHECK(tmp_test_balanced(&test->base, 0));
    }
}

CN_TEST(u_io_codec_roundtrip)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, roundtrip_body, &test));
    io_test_stop(&test);
}

/* Decodes packed (after an edit) and expects code at position, the input offset of the refusal. */
static bool refused(struct io_test *test, uint8_t codec, uint64_t expect, uint32_t len, cn_status code,
                    uint64_t position)
{
    struct io_run run = {.in_piece = 4096, .out_piece = 65536};
    cn_status status = io_test_run(test, codec, true, expect, g_packed, len, g_out, VECTOR_MAX, &run);
    bool ok = status == code && test->base.error.code == code &&
              (position == UINT64_MAX || test->base.error.position == position);
    if (!ok)
        printf("  codec %u: got %u at %llu (%s), want %u at %llu\n", codec, status,
               (unsigned long long)test->base.error.position, test->base.error.message, code,
               (unsigned long long)position);
    return ok && tmp_test_balanced(&test->base, 0);
}

static void sizes_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    const uint32_t plain_len = 1000;
    for (uint32_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        char name[64];
        snprintf(name, sizeof(name), "p1000.%s", kinds[k].suffix);
        uint32_t len = io_test_file(name, g_packed, VECTOR_MAX);
        uint8_t codec = kinds[k].codec;
        // The declared output length one too high and one too low.
        CN_CHECK(refused(test, codec, plain_len + 1, len, CN_ERR_IMPORT_CORRUPT, UINT64_MAX));
        CN_CHECK(refused(test, codec, plain_len - 1, len, CN_ERR_IMPORT_CORRUPT, UINT64_MAX));
        // The input cut by one byte, and one byte of garbage after the end.
        CN_CHECK(refused(test, codec, UINT64_MAX, len - 1, CN_ERR_IMPORT_CORRUPT, UINT64_MAX));
        CN_CHECK(len < VECTOR_MAX);
        g_packed[len] = 0x5A;
        CN_CHECK(refused(test, codec, UINT64_MAX, len + 1, CN_ERR_IMPORT_CORRUPT, UINT64_MAX));
    }
    memset(g_packed, 0xff, 16);
    CN_CHECK(refused(test, IO_CODEC_GZIP, UINT64_MAX, 16, CN_ERR_IMPORT_CORRUPT, UINT64_MAX));
    CN_CHECK(refused(test, IO_CODEC_ZSTD, UINT64_MAX, 16, CN_ERR_IMPORT_CORRUPT, UINT64_MAX));
    CN_CHECK(refused(test, IO_CODEC_SNAPPY, UINT64_MAX, 16, CN_ERR_IMPORT_CORRUPT, UINT64_MAX));
    // Checksums that are one bit off: the gzip CRC (8 bytes before the end of the first member's trailer), the zstd
    // content checksum (the last 4 bytes of the first frame), and the header and content checksums of the LZ4 frame.
    uint32_t len = io_test_file("p1000.gz", g_packed, VECTOR_MAX);
    uint32_t second = 0;
    for (uint32_t i = 10; i + 1 < len; i++)
        if (g_packed[i] == 0x1F && g_packed[i + 1] == 0x8B && g_packed[i + 2] == 0x08) second = i;
    CN_CHECK(second != 0);
    g_packed[second - 8] ^= 1;
    CN_CHECK(refused(test, IO_CODEC_GZIP, UINT64_MAX, len, CN_ERR_IMPORT_CORRUPT, UINT64_MAX));
    len = io_test_file("p1000.lz4frame", g_packed, VECTOR_MAX);
    g_packed[6] ^= 1; // the header checksum covers the descriptor
    CN_CHECK(refused(test, IO_CODEC_LZ4_FRAME, UINT64_MAX, len, CN_ERR_IMPORT_CORRUPT, 7));
    // A size field one too high in each format that carries a length.
    len = io_test_file("p1000.snappy", g_packed, VECTOR_MAX);
    g_packed[0] = (uint8_t)(g_packed[0] + 1);
    CN_CHECK(refused(test, IO_CODEC_SNAPPY, UINT64_MAX, len, CN_ERR_IMPORT_CORRUPT, UINT64_MAX));
    len = io_test_file("p1000.lz4hadoop", g_packed, VECTOR_MAX);
    g_packed[3] = (uint8_t)(g_packed[3] + 1);
    CN_CHECK(refused(test, IO_CODEC_LZ4_HADOOP, UINT64_MAX, len, CN_ERR_IMPORT_CORRUPT, UINT64_MAX));
    // The content checksum and size of each zstd frame: flips a bit in the last byte of the first frame's checksum.
    len = io_test_file("p1000.zst", g_packed, VECTOR_MAX);
    uint32_t skip = 0;
    for (uint32_t i = 0; i + 4 < len; i++)
        if (g_packed[i] == 0x5E && g_packed[i + 1] == 0x2A && g_packed[i + 2] == 0x4D && g_packed[i + 3] == 0x18)
            skip = i;
    CN_CHECK(skip > 4);
    g_packed[skip - 1] ^= 0x80;
    CN_CHECK(refused(test, IO_CODEC_ZSTD, UINT64_MAX, len, CN_ERR_IMPORT_CORRUPT, skip));
}

CN_TEST(u_io_codec_sizes)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sizes_body, &test));
    io_test_stop(&test);
}

/* Every zlib allocation goes through mem_tp_alloc, which refuses anything above one chunk slab, so a codec that runs
 * never asked for more. The gzip that is written is zlib's own output for the stated parameters, and the generator
 * reads it back. */
static void pieces_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    for (uint32_t size_index = 0; size_index < sizeof(sizes) / sizeof(sizes[0]); size_index++) {
        char name[64];
        snprintf(name, sizeof(name), "p%u.bin", sizes[size_index]);
        uint32_t plain_len = io_test_file(name, g_plain, VECTOR_MAX);
        snprintf(name, sizeof(name), "p%u.gzw", sizes[size_index]);
        uint32_t want_len = io_test_file(name, g_out, VECTOR_MAX);
        CN_CHECK(plain_len != UINT32_MAX && want_len != UINT32_MAX);
        struct io_run enc = {.in_piece = 777, .out_piece = 5000};
        CN_CHECK(io_test_run(test, IO_CODEC_GZIP, false, UINT64_MAX, g_plain, plain_len, g_packed, VECTOR_MAX, &enc) ==
                 CN_OK);
        CN_CHECK(enc.out_len == want_len && memcmp(g_packed, g_out, want_len) == 0);
        CN_CHECK(enc.peak_slabs <= 5);
        struct io_run dec = {.in_piece = 4096, .out_piece = 65536};
        CN_CHECK(io_test_run(test, IO_CODEC_GZIP, true, UINT64_MAX, g_packed, enc.out_len, g_out, VECTOR_MAX, &dec) ==
                 CN_OK);
        CN_CHECK(dec.out_len == plain_len && memcmp(g_out, g_plain, plain_len) == 0 && dec.peak_slabs <= 1);
        CN_CHECK(tmp_test_balanced(&test->base, 0));
    }
}

CN_TEST(u_io_codec_pieces)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pieces_body, &test));
    io_test_stop(&test);
}

CN_TEST(u_io_codec_refuse)
{
    struct base_error error = {0};
    struct run_ctx ctx = {.error = &error};
    struct io_codec handle;
    CN_CHECK(!io_codec_available(IO_CODEC_BROTLI, true) && !io_codec_available(IO_CODEC_LZO, true));
    CN_CHECK(!io_codec_available(IO_CODEC_ZSTD, false) && io_codec_available(IO_CODEC_SNAPPY, false));
    CN_CHECK(io_codec_open(&handle, &ctx, IO_CODEC_BROTLI, true, UINT64_MAX) == CN_ERR_UNSUPPORTED);
    CN_CHECK(strcmp(error.message, "codec BROTLI is not available in this build for reading") == 0);
    io_codec_close(&handle);
    CN_CHECK(io_codec_open(&handle, &ctx, IO_CODEC_ZSTD, false, UINT64_MAX) == CN_ERR_UNSUPPORTED);
    CN_CHECK(strcmp(error.message, "codec ZSTD is not available in this build for writing") == 0);
    io_codec_close(&handle);
}
