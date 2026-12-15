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

CN_TEST(u_base_ucd_case)
{
    uint32_t out[3] = {0, 0, 0};
    CN_CHECK(base_ucd_upper('a', out) == 1 && out[0] == 'A' && base_ucd_lower('A', out) == 1 && out[0] == 'a');
    CN_CHECK(base_ucd_upper('[', out) == 1 && out[0] == '[' && base_ucd_lower('1', out) == 1 && out[0] == '1');
    CN_CHECK(base_ucd_upper(0xDF, out) == 2 && out[0] == 'S' && out[1] == 'S');
    CN_CHECK(base_ucd_lower(0x130, out) == 2 && out[0] == 'i' && out[1] == 0x307);
    CN_CHECK(base_ucd_upper(0x1C6, out) == 1 && out[0] == 0x1C4 && base_ucd_lower(0x1C4, out) == 1 && out[0] == 0x1C6);
    CN_CHECK(base_ucd_upper(0x391, out) == 1 && out[0] == 0x391 && base_ucd_lower(0x391, out) == 1 && out[0] == 0x3B1);
    CN_CHECK(base_ucd_upper(0x3C2, out) == 1 && out[0] == 0x3A3 && base_ucd_upper(0x390, out) == 3);
    CN_CHECK(out[0] == 0x399 && out[1] == 0x308 && out[2] == 0x301);
    CN_CHECK(base_ucd_upper(0x4E00, out) == 1 && out[0] == 0x4E00 && base_ucd_lower(0x10FFFF, out) == 1);
    CN_CHECK(out[0] == 0x10FFFF && base_ucd_upper(0, out) == 1 && out[0] == 0);
    CN_CHECK(base_ucd_upper(0x1E943, out) == 1 && out[0] == 0x1E921 && base_ucd_lower(0x1E921, out) == 1);
    CN_CHECK(out[0] == 0x1E943);
    uint8_t bytes[4];
    uint32_t code_point = 0;
    CN_CHECK(base_utf8_put(0x7F, bytes) == 1 && base_utf8_put(0xE9, bytes) == 2);
    CN_CHECK(base_utf8_put(0x20AC, bytes) == 3 && base_utf8_next(bytes, 3, &code_point) == 3 && code_point == 0x20AC);
    CN_CHECK(base_utf8_put(0x1E943, bytes) == 4 && base_utf8_next(bytes, 4, &code_point) == 4 && code_point == 0x1E943);
}

#define UCD_NAME(s) (const uint8_t *)(s), sizeof(s) - 1

CN_TEST(u_base_ucd_props)
{
    CN_CHECK(base_ucd_category('A') == base_ucd_category_find(UCD_NAME("Lu")));
    CN_CHECK(base_ucd_category('a') == base_ucd_category_find(UCD_NAME("Ll")));
    CN_CHECK(base_ucd_category('0') == base_ucd_category_find(UCD_NAME("Nd")));
    CN_CHECK(base_ucd_category(' ') == base_ucd_category_find(UCD_NAME("Zs")));
    CN_CHECK(base_ucd_category(0x0378) == base_ucd_category_find(UCD_NAME("Cn")));
    CN_CHECK(base_ucd_category(0x4E00) == base_ucd_category_find(UCD_NAME("Lo")));
    CN_CHECK(base_ucd_category(0x10FFFF) == base_ucd_category_find(UCD_NAME("Cn")));
    CN_CHECK(base_ucd_category_find(UCD_NAME("lu")) == -1 && base_ucd_category_find(UCD_NAME("Letter")) == -1);

    CN_CHECK(base_ucd_script('A') == base_ucd_script_find(UCD_NAME("Latin")));
    CN_CHECK(base_ucd_script(0x03B1) == base_ucd_script_find(UCD_NAME("Greek")));
    CN_CHECK(base_ucd_script(0x4E00) == base_ucd_script_find(UCD_NAME("Han")));
    CN_CHECK(base_ucd_script(0x0378) == base_ucd_script_find(UCD_NAME("Unknown")));
    CN_CHECK(base_ucd_script_find(UCD_NAME("Grek")) == base_ucd_script(0x03B1));
    CN_CHECK(base_ucd_script_find(UCD_NAME("greek")) == base_ucd_script(0x03B1));

    CN_CHECK(base_ucd_block('A') == base_ucd_block_find(UCD_NAME("Basic Latin")));
    CN_CHECK(base_ucd_block(0x03B1) == base_ucd_block_find(UCD_NAME("Greek and Coptic")));
    CN_CHECK(base_ucd_block_find(UCD_NAME("BasicLatin")) == base_ucd_block('A'));
    CN_CHECK(base_ucd_block_find(UCD_NAME("basic-latin")) == base_ucd_block('A'));
    CN_CHECK(base_ucd_script_find(UCD_NAME("Nonexistent")) == -1 && base_ucd_block_find(UCD_NAME("Nonexistent")) == -1);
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

CN_TEST(u_base_ucd_normalization)
{
    uint32_t out[BASE_UCD_DECOMPOSITION_MAX];
    CN_CHECK(base_ucd_class('a') == 0 && base_ucd_class(0x0301) == 230 && base_ucd_class(0x0323) == 220);
    CN_CHECK(base_ucd_decompose('a', false, out) == 1 && out[0] == 'a');
    CN_CHECK(base_ucd_decompose(0xE9, false, out) == 2 && out[0] == 'e' && out[1] == 0x0301);
    CN_CHECK(base_ucd_decompose(0x1E69, false, out) == 3 && out[0] == 's' && out[1] == 0x0323 && out[2] == 0x0307);
    CN_CHECK(base_ucd_decompose(0xFB01, false, out) == 1 && out[0] == 0xFB01);
    CN_CHECK(base_ucd_decompose(0xFB01, true, out) == 2 && out[0] == 'f' && out[1] == 'i');
    CN_CHECK(base_ucd_decompose(0xAC01, false, out) == 3 && out[0] == 0x1100 && out[1] == 0x1161 && out[2] == 0x11A8);
    CN_CHECK(base_ucd_decompose(0x320E, true, out) == 4 && out[1] == 0x1100 && out[2] == 0x1161);
    CN_CHECK(base_ucd_decompose(0xFDFA, true, out) == BASE_UCD_DECOMPOSITION_MAX);
    CN_CHECK(base_ucd_compose('e', 0x0301) == 0xE9 && base_ucd_compose('e', 'e') == 0);
    CN_CHECK(base_ucd_compose(0x1100, 0x1161) == 0xAC00 && base_ucd_compose(0xAC00, 0x11A8) == 0xAC01);
    CN_CHECK(base_ucd_compose(0xAC01, 0x11A8) == 0 && base_ucd_compose(0x0915, 0x093C) == 0);
}
