/* Byte cursors, LEB128 and narrowing. */
#include "cn_test.h"

#include "base.h"

CN_TEST(u_base_cursor_round_trip)
{
    uint8_t buffer[31];
    base_wcursor out = {buffer, buffer + sizeof buffer};
    CN_CHECK(base_wr_u8(&out, 0xA5));
    CN_CHECK(base_wr_u16le(&out, 0x1234));
    CN_CHECK(base_wr_u32le(&out, 0x89ABCDEF));
    CN_CHECK(base_wr_u32be(&out, 0x89ABCDEF));
    CN_CHECK(base_wr_u64le(&out, 0x0102030405060708));
    CN_CHECK(base_wr_u64be(&out, 0x0102030405060708));
    CN_CHECK(base_wr_bytes(&out, (const uint8_t *)"abcd", 4));
    CN_CHECK(base_wcursor_remaining(&out) == 0);
    CN_CHECK(buffer[1] == 0x34 && buffer[3] == 0xEF && buffer[7] == 0x89 && buffer[11] == 0x08 && buffer[19] == 0x01);

    base_cursor reader = {buffer, buffer + sizeof buffer};
    uint8_t byte = 0;
    uint16_t half = 0;
    uint32_t word = 0;
    uint64_t little = 0;
    uint64_t big = 0;
    const uint8_t *tail = nullptr;
    CN_CHECK(base_rd_u8(&reader, &byte) && byte == 0xA5);
    CN_CHECK(base_rd_u16le(&reader, &half) && half == 0x1234);
    CN_CHECK(base_rd_u32le(&reader, &word) && word == 0x89ABCDEF);
    CN_CHECK(base_rd_u32be(&reader, &word) && word == 0x89ABCDEF);
    CN_CHECK(base_rd_u64le(&reader, &little) && little == 0x0102030405060708);
    CN_CHECK(base_rd_u64be(&reader, &big) && big == 0x0102030405060708);
    CN_CHECK(base_rd_bytes(&reader, 4, &tail) && memcmp(tail, "abcd", 4) == 0);
    CN_CHECK(base_cursor_remaining(&reader) == 0);
}

CN_TEST(u_base_cursor_short)
{
    uint8_t buffer[7] = {1, 2, 3, 4, 5, 6, 7};
    base_cursor reader = {buffer, buffer + 7};
    uint64_t little = 1;
    uint64_t big = 1;
    const uint8_t *bytes = buffer;
    CN_CHECK(!base_rd_u64le(&reader, &little) && little == 0);
    CN_CHECK(!base_rd_u64be(&reader, &big) && big == 0);
    CN_CHECK(!base_rd_bytes(&reader, 8, &bytes) && bytes == nullptr);
    CN_CHECK(reader.p == buffer);
    base_cursor two = {buffer + 5, buffer + 7};
    uint32_t word = 1;
    uint16_t half = 0;
    CN_CHECK(!base_rd_u32le(&two, &word) && word == 0 && two.p == buffer + 5);
    CN_CHECK(!base_rd_u32be(&two, &word) && word == 0 && two.p == buffer + 5);
    CN_CHECK(base_rd_u16le(&two, &half) && half == 0x0706);
    uint8_t byte = 1;
    CN_CHECK(!base_rd_u8(&two, &byte) && byte == 0);
    CN_CHECK(!base_rd_u16le(&two, &half) && half == 0);

    base_wcursor out = {buffer, buffer + 7};
    CN_CHECK(!base_wr_u64le(&out, 0) && !base_wr_u64be(&out, 0) && !base_wr_bytes(&out, buffer, 8));
    CN_CHECK(out.p == buffer && buffer[0] == 1);
    out.p = buffer + 4;
    CN_CHECK(!base_wr_u32le(&out, 0) && !base_wr_u32be(&out, 0) && base_wr_u16le(&out, 0) && base_wr_u8(&out, 0));
    CN_CHECK(!base_wr_u8(&out, 0) && !base_wr_u16le(&out, 0) && !base_wr_leb128(&out, 0));
}

CN_TEST(u_base_leb128)
{
    static const uint64_t values[] = {0, 1, 127, 128, 16383, 16384, UINT32_MAX, (uint64_t)1 << 63, UINT64_MAX};
    static const uint32_t sizes[] = {1, 1, 1, 2, 2, 3, 5, 10, 10};
    for (uint32_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        uint8_t buffer[10];
        CN_CHECK(base_leb128_size(values[i]) == sizes[i]);
        base_wcursor out = {buffer, buffer + sizes[i] - 1};
        CN_CHECK(!base_wr_leb128(&out, values[i]) && out.p == buffer);
        out.end = buffer + sizes[i];
        CN_CHECK(base_wr_leb128(&out, values[i]) && out.p == out.end);
        base_cursor reader = {buffer, buffer + sizes[i]};
        uint64_t value = 0;
        CN_CHECK(base_rd_leb128(&reader, &value) && value == values[i] && reader.p == reader.end);
        base_cursor cut = {buffer, buffer + sizes[i] - 1};
        CN_CHECK(!base_rd_leb128(&cut, &value) && value == 0 && cut.p == buffer);
    }
}

CN_TEST(u_base_leb128_reject)
{
    static const uint8_t overlong[] = {0x80, 0x00};
    static const uint8_t overflow[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02};
    static const uint8_t eleven[] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x81, 0x00};
    uint64_t value = 1;
    base_cursor reader = {overlong, overlong + sizeof overlong};
    CN_CHECK(!base_rd_leb128(&reader, &value) && value == 0 && reader.p == overlong);
    reader = (base_cursor){overflow, overflow + sizeof overflow};
    CN_CHECK(!base_rd_leb128(&reader, &value));
    reader = (base_cursor){eleven, eleven + sizeof eleven};
    CN_CHECK(!base_rd_leb128(&reader, &value));
}

CN_TEST(u_base_narrow)
{
    uint32_t word = 1;
    uint16_t half = 1;
    uint8_t byte = 1;
    CN_CHECK(base_narrow_u32(UINT32_MAX, &word) && word == UINT32_MAX);
    CN_CHECK(!base_narrow_u32((uint64_t)UINT32_MAX + 1, &word) && word == 0);
    CN_CHECK(base_narrow_u16(UINT16_MAX, &half) && half == UINT16_MAX);
    CN_CHECK(!base_narrow_u16(UINT16_MAX + 1, &half) && half == 0);
    CN_CHECK(base_narrow_u8(UINT8_MAX, &byte) && byte == UINT8_MAX);
    CN_CHECK(!base_narrow_u8(UINT8_MAX + 1, &byte) && byte == 0);
}
