/* Strict UTF-8 validation on the classic edge cases. */
#include "cn_test.h"

#include "base.h"

struct utf8_case {
    const char *bytes;
    size_t len;
    size_t first_bad;
};

CN_TEST(u_base_utf8)
{
    static const struct utf8_case cases[] = {
        {"", 0, 0},
        {"plain ascii, longer than one word", 33, 33},
        {"\x7F", 1, 1},
        {"\xC2\x80\xDF\xBF", 4, 4},
        {"\xE0\xA0\x80\xEF\xBF\xBF", 6, 6},
        {"\xED\x9F\xBF\xEE\x80\x80", 6, 6},
        {"\xF0\x90\x80\x80\xF4\x8F\xBF\xBF", 8, 8},
        {"abcdefgh\xCE\xBA\xE1\xBD\xB9\xCF\x83\xCE\xBC\xCE\xB5", 19, 19},
        {"\x80", 1, 0},
        {"\xBF", 1, 0},
        {"\xC0\x80", 2, 0},
        {"\xC1\xBF", 2, 0},
        {"\xE0\x9F\xBF", 3, 0},
        {"\xF0\x8F\xBF\xBF", 4, 0},
        {"\xED\xA0\x80", 3, 0},
        {"\xED\xBF\xBF", 3, 0},
        {"\xF4\x90\x80\x80", 4, 0},
        {"\xF5\x80\x80\x80", 4, 0},
        {"\xFE", 1, 0},
        {"\xFF", 1, 0},
        {"ab\xC2", 3, 2},
        {"ab\xE1\x80", 4, 2},
        {"ab\xF1\x80\x80", 5, 2},
        {"\xC2\x41", 2, 0},
        {"\xE1\x80\x41", 3, 0},
        {"\xF1\x80\x80\x41", 4, 0},
        {"abcdefgh12345678\xC3", 17, 16},
        {"abcdefg\xC3\xA9xyz", 12, 12},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        CN_CHECK(base_utf8_check((const uint8_t *)cases[i].bytes, cases[i].len) == cases[i].first_bad);
}
