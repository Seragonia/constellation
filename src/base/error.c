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

/* The longest prefix of at most BASE_DIAG_NAME_BYTES bytes that ends on a character boundary. */
static uint8_t diag_cut(cn_slice name, uint8_t *dst)
{
    uint64_t len = name.len;
    if (len > BASE_DIAG_NAME_BYTES) {
        len = BASE_DIAG_NAME_BYTES;
        while (len > 0 && (name.ptr[len] & 0xC0) == 0x80) len--;
    }
    if (len != 0) memcpy(dst, name.ptr, (size_t)len);
    return (uint8_t)len;
}

void base_error_set_diag(struct base_error *err, uint8_t kind, cn_slice name)
{
    if (err == nullptr) return;
    memset(err->names, 0, sizeof err->names);
    memset(err->suggestion_len, 0, sizeof err->suggestion_len);
    err->suggestion_count = 0;
    err->diag_kind = kind;
    err->name_len = diag_cut(name, err->names[0]);
}

void base_error_suggest(struct base_error *err, cn_slice name)
{
    if (err == nullptr || err->suggestion_count == BASE_DIAG_SUGGESTIONS) return;
    uint8_t i = err->suggestion_count++;
    err->suggestion_len[i] = diag_cut(name, err->names[1 + i]);
}
