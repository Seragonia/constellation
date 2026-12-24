/* Unicode code point classes, simple case folding, full case mappings and normalization over the generated tables. */
#include "base.h"

#include "ucd_table.h"

static bool ucd_in(const uint32_t (*ranges)[2], size_t n, uint32_t code_point)
{
    size_t low = 0, high = n;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (ranges[mid][1] < code_point)
            low = mid + 1;
        else
            high = mid;
    }
    return low < n && ranges[low][0] <= code_point;
}

#define UCD_IN(table, cp) ucd_in((table), sizeof(table) / sizeof((table)[0]), (cp))

bool base_ucd_is_xid_start(uint32_t code_point)
{
    return UCD_IN(ucd_xid_start, code_point);
}

bool base_ucd_is_xid_continue(uint32_t code_point)
{
    return UCD_IN(ucd_xid_continue, code_point);
}

bool base_ucd_is_space(uint32_t code_point)
{
    return UCD_IN(ucd_white_space, code_point);
}

bool base_ucd_is_alphabetic(uint32_t code_point)
{
    return UCD_IN(ucd_alphabetic, code_point);
}

bool base_ucd_is_lowercase(uint32_t code_point)
{
    return UCD_IN(ucd_lowercase, code_point);
}

bool base_ucd_is_uppercase(uint32_t code_point)
{
    return UCD_IN(ucd_uppercase, code_point);
}

bool base_ucd_is_cased(uint32_t code_point)
{
    return UCD_IN(ucd_cased, code_point);
}

bool base_ucd_is_case_ignorable(uint32_t code_point)
{
    return UCD_IN(ucd_case_ignorable, code_point);
}

static size_t ucd_case(const int32_t (*table)[4], size_t n, uint32_t code_point, uint32_t out[3])
{
    size_t low = 0, high = n;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if ((uint32_t)table[mid][0] < code_point)
            low = mid + 1;
        else
            high = mid;
    }
    if (low == n || (uint32_t)table[low][0] != code_point) {
        out[0] = code_point;
        return 1;
    }
    size_t count = 0;
    for (size_t i = 1; i < 4 && table[low][i] != 0; i++) out[count++] = (uint32_t)table[low][i];
    return count;
}

size_t base_ucd_upper(uint32_t code_point, uint32_t out[3])
{
    return ucd_case(ucd_upper, sizeof ucd_upper / sizeof ucd_upper[0], code_point, out);
}

size_t base_ucd_lower(uint32_t code_point, uint32_t out[3])
{
    return ucd_case(ucd_lower, sizeof ucd_lower / sizeof ucd_lower[0], code_point, out);
}

uint32_t base_ucd_fold(uint32_t code_point)
{
    // The last run whose first code point is at or below code_point.
    size_t low = 0, high = sizeof ucd_fold / sizeof ucd_fold[0];
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if ((uint32_t)ucd_fold[mid][0] <= code_point)
            low = mid + 1;
        else
            high = mid;
    }
    if (low == 0) return code_point;
    const int32_t *run = ucd_fold[low - 1];
    uint32_t offset = code_point - (uint32_t)run[0];
    uint32_t stride = (uint32_t)run[2];
    if (offset % stride != 0 || offset / stride >= (uint32_t)run[1]) return code_point;
    return (uint32_t)((int32_t)code_point + run[3]);
}

static uint32_t ucd_value(const uint32_t (*runs)[3], size_t n, uint32_t code_point, uint32_t fallback)
{
    size_t low = 0, high = n;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (runs[mid][0] <= code_point)
            low = mid + 1;
        else
            high = mid;
    }
    if (low == 0 || runs[low - 1][1] < code_point) return fallback;
    return runs[low - 1][2];
}

#define UCD_VALUE(table, cp, fallback) ucd_value((table), sizeof(table) / sizeof((table)[0]), (cp), (fallback))

uint8_t base_ucd_category(uint32_t code_point)
{
    return (uint8_t)UCD_VALUE(ucd_category_runs, code_point, UCD_CATEGORY_CN);
}

uint16_t base_ucd_script(uint32_t code_point)
{
    return (uint16_t)UCD_VALUE(ucd_script_runs, code_point, UCD_SCRIPT_UNKNOWN);
}

uint16_t base_ucd_block(uint32_t code_point)
{
    return (uint16_t)UCD_VALUE(ucd_block_runs, code_point, UINT16_MAX);
}

static bool ucd_loose_skip(uint8_t c)
{
    return c == ' ' || c == '-' || c == '_';
}

static uint8_t ucd_ascii_lower(uint8_t c)
{
    return (uint8_t)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
}

static bool ucd_loose_equal(const uint8_t *name, size_t len, const char *candidate)
{
    const uint8_t *other = (const uint8_t *)candidate;
    size_t i = 0, j = 0;
    for (;;) {
        while (i < len && ucd_loose_skip(name[i])) i++;
        while (other[j] != 0 && ucd_loose_skip(other[j])) j++;
        if (i == len || other[j] == 0) return i == len && other[j] == 0;
        if (ucd_ascii_lower(name[i]) != ucd_ascii_lower(other[j])) return false;
        i++;
        j++;
    }
}

int base_ucd_category_find(const uint8_t *name, size_t len)
{
    if (len != 2) return -1;
    for (size_t i = 0; i < sizeof ucd_category_names / sizeof ucd_category_names[0]; i++)
        if (memcmp(name, ucd_category_names[i], 2) == 0) return (int)i;
    return -1;
}

int base_ucd_script_find(const uint8_t *name, size_t len)
{
    for (size_t i = 0; i < sizeof ucd_script_long / sizeof ucd_script_long[0]; i++)
        if (ucd_loose_equal(name, len, ucd_script_long[i]) || ucd_loose_equal(name, len, ucd_script_short[i]))
            return (int)i;
    return -1;
}

int base_ucd_block_find(const uint8_t *name, size_t len)
{
    for (size_t i = 0; i < sizeof ucd_block_names / sizeof ucd_block_names[0]; i++)
        if (ucd_loose_equal(name, len, ucd_block_names[i])) return (int)i;
    return -1;
}

static_assert(UCD_DECOMPOSITION_MAX == BASE_UCD_DECOMPOSITION_MAX);

uint8_t base_ucd_class(uint32_t code_point)
{
    return (uint8_t)UCD_VALUE(ucd_class_runs, code_point, 0);
}

/* Hangul syllables, by the algorithm of chapter 3.12: 19 leading, 21 vowel and 28 trailing jamo. */
enum : uint32_t {
    HANGUL_S = 0xAC00,
    HANGUL_L = 0x1100,
    HANGUL_V = 0x1161,
    HANGUL_T = 0x11A7,
    HANGUL_V_COUNT = 21,
    HANGUL_T_COUNT = 28,
    HANGUL_N = HANGUL_V_COUNT * HANGUL_T_COUNT,
    HANGUL_COUNT = 19 * HANGUL_N
};

size_t base_ucd_decompose(uint32_t code_point, bool compat, uint32_t out[BASE_UCD_DECOMPOSITION_MAX])
{
    if (code_point - HANGUL_S < HANGUL_COUNT) {
        uint32_t index = code_point - HANGUL_S, trail = index % HANGUL_T_COUNT;
        out[0] = HANGUL_L + index / HANGUL_N;
        out[1] = HANGUL_V + index % HANGUL_N / HANGUL_T_COUNT;
        out[2] = HANGUL_T + trail;
        return trail == 0 ? 2 : 3;
    }
    size_t low = 0, high = sizeof ucd_decomposition / sizeof ucd_decomposition[0];
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (ucd_decomposition[mid][0] < code_point)
            low = mid + 1;
        else
            high = mid;
    }
    const uint32_t *row =
        low < sizeof ucd_decomposition / sizeof ucd_decomposition[0] ? ucd_decomposition[low] : nullptr;
    const uint32_t len = row != nullptr && row[0] == code_point ? row[compat ? 4 : 2] : 0;
    if (len == 0) {
        out[0] = code_point;
        return 1;
    }
    for (uint32_t i = 0; i < len; i++) out[i] = ucd_decomposition_pool[row[compat ? 3 : 1] + i][0];
    return len;
}

uint32_t base_ucd_compose(uint32_t first, uint32_t second)
{
    if (first - HANGUL_L < 19 && second - HANGUL_V < HANGUL_V_COUNT)
        return HANGUL_S + ((first - HANGUL_L) * HANGUL_V_COUNT + second - HANGUL_V) * HANGUL_T_COUNT;
    if (first - HANGUL_S < HANGUL_COUNT && (first - HANGUL_S) % HANGUL_T_COUNT == 0 &&
        second - HANGUL_T - 1 < HANGUL_T_COUNT - 1)
        return first + second - HANGUL_T;
    size_t low = 0, high = sizeof ucd_composite / sizeof ucd_composite[0];
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        const uint32_t *row = ucd_composite[mid];
        if (row[0] < first || (row[0] == first && row[1] < second))
            low = mid + 1;
        else
            high = mid;
    }
    if (low == sizeof ucd_composite / sizeof ucd_composite[0]) return 0;
    return ucd_composite[low][0] == first && ucd_composite[low][1] == second ? ucd_composite[low][2] : 0;
}
