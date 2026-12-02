/* Filling a caller's error object. */
#include "base.h"

cn_status base_error_set(struct base_error *err, cn_status code, uint32_t detail, const char *message)
{
    if (err == nullptr) return code;
    *err = (struct base_error){.code = code, .detail = detail, .position = UINT64_MAX};
    if (message == nullptr) return code;
    // A loop, not strnlen: the CRT declares it imported, and the fuzz targets link base with the static CRT.
    size_t len = 0;
    while (len < BASE_ERROR_MESSAGE_BYTES && message[len] != 0) len++;
    if (len == BASE_ERROR_MESSAGE_BYTES) {
        len--;
        // Never end on half a UTF-8 character.
        while (len > 0 && ((uint8_t)message[len] & 0xC0) == 0x80) len--;
    }
    memcpy(err->message, message, len);
    return code;
}
