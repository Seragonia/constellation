/* Filling a caller's error object. */
#include "base.h"

cn_status base_error_set(struct base_error *err, cn_status code, uint32_t detail, const char *message)
{
    if (err == nullptr) return code;
    *err = (struct base_error){.code = code, .detail = detail, .position = UINT64_MAX};
    if (message == nullptr) return code;
    // A loop instead of strnlen, because the CRT declares it imported and the fuzz targets link base with the static
    // CRT.
    size_t len = 0;
    while (len < BASE_ERROR_MESSAGE_BYTES && message[len] != 0) len++;
    if (len == BASE_ERROR_MESSAGE_BYTES) len--;
    memcpy(err->message, message, len);
    err->message[base_utf8_keep(err->message, len)] = 0;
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

#ifndef NDEBUG
#ifdef _WIN32
// NOLINTBEGIN(readability-identifier-naming): Windows names
__declspec(dllimport) void *__stdcall GetStdHandle(unsigned long handle);
__declspec(dllimport) int __stdcall WriteFile(void *file, const void *bytes, unsigned long len, unsigned long *written,
                                              void *overlapped);
// NOLINTEND(readability-identifier-naming)
static void assert_write(const char *bytes, size_t len)
{
    unsigned long written = 0;
    (void)WriteFile(GetStdHandle((unsigned long)-12), bytes, (unsigned long)len, &written, nullptr);
}
#else
#include <unistd.h>
static void assert_write(const char *bytes, size_t len)
{
    (void)!write(2, bytes, len);
}
#endif

/* No CRT stream is used, because the fuzz targets link base with the static CRT. */
void base_assert_fail(const char *file, int line)
{
    char text[24];
    size_t at = sizeof text;
    text[--at] = 10;
    for (unsigned rest = (unsigned)line; at > 1; rest /= 10) {
        text[--at] = (char)('0' + rest % 10);
        if (rest < 10) break;
    }
    text[--at] = ':';
    size_t len = 0;
    while (file[len] != 0) len++;
    assert_write("ASSERT ", 7);
    assert_write(file, len);
    assert_write(text + at, sizeof text - at);
    __builtin_trap();
}
#endif
