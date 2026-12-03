/* Strict UTF-8 validation and decoding. */
#include "base.h"

size_t base_utf8_next(const uint8_t *bytes, size_t n, uint32_t *code_point)
{
    *code_point = 0;
    if (n == 0) return 0;
    uint8_t lead = bytes[0];
    if (lead < 0x80) {
        *code_point = lead;
        return 1;
    }
    // The second byte's range carries every overlong, surrogate and above-U+10FFFF rule.
    size_t len = 0;
    uint8_t second_low = 0x80;
    uint8_t second_high = 0xBF;
    uint32_t value = 0;
    if (lead >= 0xC2 && lead <= 0xDF) {
        len = 2;
        value = lead & 0x1Fu;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        len = 3;
        value = lead & 0x0Fu;
        if (lead == 0xE0) second_low = 0xA0;
        if (lead == 0xED) second_high = 0x9F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        len = 4;
        value = lead & 0x07u;
        if (lead == 0xF0) second_low = 0x90;
        if (lead == 0xF4) second_high = 0x8F;
    } else {
        return 0;
    }
    if (n < len || bytes[1] < second_low || bytes[1] > second_high) return 0;
    for (size_t j = 1; j < len; j++) {
        if ((bytes[j] & 0xC0) != 0x80) return 0;
        value = value << 6 | (bytes[j] & 0x3Fu);
    }
    *code_point = value;
    return len;
}

size_t base_utf8_put(uint32_t code_point, uint8_t out[4])
{
    if (code_point < 0x80) {
        out[0] = (uint8_t)code_point;
        return 1;
    }
    if (code_point < 0x800) {
        out[0] = (uint8_t)(0xC0 | code_point >> 6);
        out[1] = (uint8_t)(0x80 | (code_point & 0x3Fu));
        return 2;
    }
    if (code_point < 0x10000) {
        out[0] = (uint8_t)(0xE0 | code_point >> 12);
        out[1] = (uint8_t)(0x80 | (code_point >> 6 & 0x3Fu));
        out[2] = (uint8_t)(0x80 | (code_point & 0x3Fu));
        return 3;
    }
    out[0] = (uint8_t)(0xF0 | code_point >> 18);
    out[1] = (uint8_t)(0x80 | (code_point >> 12 & 0x3Fu));
    out[2] = (uint8_t)(0x80 | (code_point >> 6 & 0x3Fu));
    out[3] = (uint8_t)(0x80 | (code_point & 0x3Fu));
    return 4;
}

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
        uint32_t code_point = 0;
        size_t len = base_utf8_next(bytes + i, n - i, &code_point);
        if (len == 0) return i;
        i += len;
    }
    return n;
}
