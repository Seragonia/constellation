#include <stddef.h>

#include "api_internal.h"

static_assert(sizeof(cn_error) == sizeof(struct base_error));

/* The cn_error may sit at any address, so fields are copied out and never read through a cast. */
#define API_FIELD(err, field, out)                                                                                     \
    memcpy(&(out), (const uint8_t *)(err) + offsetof(struct base_error, field), sizeof(out))

uint32_t cn_abi_version(void)
{
    return 1; // major 0 in the high half, minor 1
}

const char *cn_version_string(void)
{
    return "constellation 0.1.0";
}

uint32_t cn_error_code(const cn_error *err)
{
    cn_status code = CN_OK;
    if (err != nullptr) API_FIELD(err, code, code);
    return code;
}

uint32_t cn_error_detail(const cn_error *err)
{
    uint32_t detail = 0;
    if (err != nullptr) API_FIELD(err, detail, detail);
    return detail;
}

uint32_t cn_error_phase(const cn_error *err)
{
    uint32_t phase = 0;
    if (err != nullptr) API_FIELD(err, phase, phase);
    return phase;
}

uint64_t cn_error_position(const cn_error *err)
{
    uint64_t position = UINT64_MAX;
    if (err != nullptr) API_FIELD(err, position, position);
    return position;
}

int64_t cn_error_os(const cn_error *err)
{
    int64_t os_error = 0;
    if (err != nullptr) API_FIELD(err, os_error, os_error);
    return os_error;
}

uint32_t cn_error_retryable(const cn_error *err)
{
    uint32_t code = cn_error_code(err);
    return code == CN_ERR_CONFLICT || code == CN_ERR_SERIALIZATION || code == CN_ERR_BUSY;
}

uint32_t cn_error_kind(const cn_error *err)
{
    uint8_t kind = 0;
    if (err != nullptr) API_FIELD(err, diag_kind, kind);
    return kind;
}

/* Character pointers may alias any object, so the strings are returned in place. */
const char *cn_error_message(const cn_error *err)
{
    return err == nullptr ? "" : (const char *)err + offsetof(struct base_error, message);
}

const char *cn_error_language_code(const cn_error *err)
{
    return err == nullptr ? "" : (const char *)err + offsetof(struct base_error, language_code);
}

cn_status cn_error_token(const cn_error *err, uint8_t token[32])
{
    if (token == nullptr) return CN_ERR_ARGUMENT;
    memset(token, 0, 32);
    if (cn_error_code(err) != CN_COMMIT_UNKNOWN) return CN_ERR_MISUSE;
    memcpy(token, (const uint8_t *)err + offsetof(struct base_error, token), 32);
    return CN_OK;
}

static cn_status api_diag_name(const cn_error *err, uint32_t index, char *buf, uint32_t cap, uint32_t *n)
{
    if (n == nullptr || (buf == nullptr && cap != 0)) return CN_ERR_ARGUMENT;
    *n = 0;
    uint8_t len = 0;
    if (err == nullptr) return CN_EOF;
    if (index == 0) {
        API_FIELD(err, name_len, len);
    } else {
        uint8_t count = 0;
        API_FIELD(err, suggestion_count, count);
        if (index > count || index > BASE_DIAG_SUGGESTIONS) return CN_EOF;
        memcpy(&len, (const uint8_t *)err + offsetof(struct base_error, suggestion_len) + index - 1, 1);
    }
    if (len > BASE_DIAG_NAME_BYTES) return CN_ERR_INTERNAL;
    if (cap < len) {
        *n = len;
        return CN_ERR_ARGUMENT;
    }
    memcpy(buf, (const uint8_t *)err + offsetof(struct base_error, names) + (size_t)index * BASE_DIAG_NAME_BYTES, len);
    *n = len;
    return CN_OK;
}

cn_status cn_error_name(const cn_error *err, char *buf, uint32_t cap, uint32_t *n)
{
    cn_status status = api_diag_name(err, 0, buf, cap, n);
    return status == CN_EOF ? CN_OK : status;
}

cn_status cn_error_suggestion(const cn_error *err, uint32_t index, char *buf, uint32_t cap, uint32_t *n)
{
    return index == UINT32_MAX ? CN_EOF : api_diag_name(err, index + 1, buf, cap, n);
}
