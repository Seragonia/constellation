/* UTF-8 decoding, the Unicode tables and the diagnostics block of the error. */
#include "cn_test.h"

#include "base.h"

CN_TEST(u_base_ucd_tables)
{
    uint32_t code_point = 0;
    CN_CHECK(base_utf8_next((const uint8_t *)"A", 1, &code_point) == 1 && code_point == 'A');
    CN_CHECK(base_utf8_next((const uint8_t *)"\xC3\xA9", 2, &code_point) == 2 && code_point == 0xE9);
    CN_CHECK(base_utf8_next((const uint8_t *)"\xE2\x82\xAC", 3, &code_point) == 3 && code_point == 0x20AC);
    CN_CHECK(base_utf8_next((const uint8_t *)"\xF0\x9F\x98\x80", 4, &code_point) == 4 && code_point == 0x1F600);
    CN_CHECK(base_utf8_next((const uint8_t *)"\xF0\x9F\x98", 3, &code_point) == 0 && code_point == 0);
    CN_CHECK(base_utf8_next((const uint8_t *)"\xC0\xAF", 2, &code_point) == 0);
    CN_CHECK(base_utf8_next((const uint8_t *)"\xED\xA0\x80", 3, &code_point) == 0);
    CN_CHECK(base_utf8_next((const uint8_t *)"", 0, &code_point) == 0);

    CN_CHECK(base_ucd_is_xid_start('a') && base_ucd_is_xid_start('Z') && !base_ucd_is_xid_start('_'));
    CN_CHECK(!base_ucd_is_xid_start('1') && base_ucd_is_xid_continue('1') && base_ucd_is_xid_continue('_'));
    CN_CHECK(base_ucd_is_xid_start(0x4E00) && base_ucd_is_xid_start(0xE9) && !base_ucd_is_xid_start(0x20AC));
    CN_CHECK(base_ucd_is_xid_continue(0x0301) && !base_ucd_is_xid_start(0x0301));
    CN_CHECK(!base_ucd_is_xid_start(0x110000) && !base_ucd_is_xid_continue(0x10FFFF));
    CN_CHECK(base_ucd_is_space(' ') && base_ucd_is_space('\t') && base_ucd_is_space(0x85));
    CN_CHECK(base_ucd_is_space(0x3000) && base_ucd_is_space(0x2029) && !base_ucd_is_space(0x200B));
    CN_CHECK(!base_ucd_is_space('a') && !base_ucd_is_space(0));

    CN_CHECK(base_ucd_fold('A') == 'a' && base_ucd_fold('a') == 'a' && base_ucd_fold('[') == '[');
    CN_CHECK(base_ucd_fold(0x100) == 0x101 && base_ucd_fold(0x101) == 0x101 && base_ucd_fold(0x102) == 0x103);
    CN_CHECK(base_ucd_fold(0x391) == 0x3B1 && base_ucd_fold(0x3A3) == 0x3C3 && base_ucd_fold(0x3C2) == 0x3C3);
    CN_CHECK(base_ucd_fold(0x1E9E) == 0xDF && base_ucd_fold(0x10400) == 0x10428 && base_ucd_fold(0x212A) == 'k');
    CN_CHECK(base_ucd_fold(0) == 0 && base_ucd_fold(0x10FFFF) == 0x10FFFF);
}

CN_TEST(u_base_error_diag)
{
    struct base_error err;
    (void)base_error_set(&err, CN_ERR_SEMANTIC, 0, "unknown");
    base_error_set_diag(&err, CN_DIAG_UNKNOWN_NAME, (cn_slice){(const uint8_t *)"nmae", 4});
    base_error_suggest(&err, (cn_slice){(const uint8_t *)"name", 4});
    base_error_suggest(&err, (cn_slice){(const uint8_t *)"same", 4});
    base_error_suggest(&err, (cn_slice){(const uint8_t *)"mane", 4});
    base_error_suggest(&err, (cn_slice){(const uint8_t *)"fourth", 6});
    CN_CHECK(err.diag_kind == CN_DIAG_UNKNOWN_NAME && err.name_len == 4 && memcmp(err.names[0], "nmae", 4) == 0);
    CN_CHECK(err.suggestion_count == 3 && err.suggestion_len[2] == 4 && memcmp(err.names[3], "mane", 4) == 0);
    // 63 ASCII bytes then a 2-byte character across byte 64: the cut keeps 63 bytes.
    uint8_t long_name[70];
    memset(long_name, 'x', sizeof long_name);
    long_name[63] = 0xC3;
    long_name[64] = 0xA9;
    base_error_set_diag(&err, CN_DIAG_UNKNOWN_NAME, (cn_slice){long_name, sizeof long_name});
    CN_CHECK(err.name_len == 63 && err.suggestion_count == 0 && err.names[1][0] == 0);
    long_name[63] = 'x';
    long_name[64] = 'x';
    base_error_set_diag(&err, CN_DIAG_TYPE, (cn_slice){long_name, sizeof long_name});
    CN_CHECK(err.name_len == 64 && err.diag_kind == CN_DIAG_TYPE);
    // A new error clears the block.
    (void)base_error_set(&err, CN_ERR_IO, 0, nullptr);
    CN_CHECK(err.diag_kind == 0 && err.name_len == 0 && err.names[0][0] == 0);
    base_error_set_diag(nullptr, CN_DIAG_SYNTAX, (cn_slice){long_name, 1});
    base_error_suggest(nullptr, (cn_slice){long_name, 1});
}
