/* Unicode code point classes and simple case folding over the generated tables. */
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
