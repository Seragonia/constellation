/* Strict UTF-8 validation. */
#include "base.h"

size_t base_utf8_check(const uint8_t *bytes, size_t n)
{
    size_t i = 0;
    while (i < n) {
        if (n - i >= 8) {
            uint64_t word;
            memcpy(&word, bytes + i, sizeof word);
            if ((word & 0x8080808080808080) == 0) {
                i += 8;
                continue;
            }
        }
        uint8_t lead = bytes[i];
        if (lead < 0x80) {
            i++;
            continue;
        }
        // The second byte's range carries every overlong, surrogate and above-U+10FFFF rule.
        size_t len = 0;
        uint8_t second_low = 0x80;
        uint8_t second_high = 0xBF;
        if (lead >= 0xC2 && lead <= 0xDF) {
            len = 2;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            len = 3;
            if (lead == 0xE0) second_low = 0xA0;
            if (lead == 0xED) second_high = 0x9F;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            len = 4;
            if (lead == 0xF0) second_low = 0x90;
            if (lead == 0xF4) second_high = 0x8F;
        } else {
            return i;
        }
        if (n - i < len || bytes[i + 1] < second_low || bytes[i + 1] > second_high) return i;
        for (size_t j = 2; j < len; j++)
            if ((bytes[i + j] & 0xC0) != 0x80) return i;
        i += len;
    }
    return n;
}
