/* cn_bind_source and cn_bind_sink: the host's callbacks copied onto the statement's parameter, which the next execution
 * carries with its values. The callbacks are not called here. */
#include "api_stmt.h"

/* The caller's struct, its first known bytes copied out, checked the way cn_open checks its options: a struct_size
 * below 4 is CN_ERR_ARGUMENT, a nonzero byte past the known fields is CN_ERR_MISUSE, and a shorter struct leaves the
 * fields it lacks zero. Only the bytes the caller's struct_size names are read. */
static cn_status host_struct_copy(const void *input, void *out, uint32_t known)
{
    uint32_t size = 0;
    memcpy(&size, input, sizeof size);
    if (size < sizeof size) return CN_ERR_ARGUMENT;
    const uint8_t *bytes = input;
    for (uint32_t i = known; i < size; i++)
        if (bytes[i] != 0) return CN_ERR_MISUSE;
    memset(out, 0, known);
    memcpy(out, input, size < known ? size : known);
    return CN_OK;
}

static cn_status host_bind(cn_stmt handle, const char *name, uint64_t name_len, uint8_t kind, const void *callbacks)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    if (name == nullptr || name_len == 0) return CN_ERR_ARGUMENT;
    CN_TRY(api_enter(&runtime));
    cn_status status = api_acquire(runtime, handle.v, CN_KIND_STMT, &object);
    if (status != CN_OK) {
        api_leave();
        return status;
    }
    struct api_stmt *stmt = object;
    status = api_call_begin(stmt->conn);
    if (status == CN_OK) {
        status = CN_ERR_ARGUMENT;
        for (uint32_t i = 0; i < stmt->n_params; i++) {
            struct api_param *param = &stmt->params[i];
            if (param->name_len != name_len || memcmp(param->name, name, name_len) != 0) continue;
            if (kind == API_HOST_SOURCE)
                memcpy(&param->host.source, callbacks, sizeof param->host.source);
            else
                memcpy(&param->host.sink, callbacks, sizeof param->host.sink);
            param->host_kind = kind;
            param->value = nullptr;
            param->value_len = 0;
            status = CN_OK;
            break;
        }
        api_call_end(stmt->conn);
    }
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
    return status;
}

cn_status cn_bind_source(cn_stmt handle, const char *name, uint64_t name_len, const cn_source *source)
{
    if (source == nullptr) return CN_ERR_ARGUMENT;
    cn_source copy = {0};
    CN_TRY(host_struct_copy(source, &copy, sizeof copy));
    if (copy.read == nullptr) return CN_ERR_ARGUMENT;
    return host_bind(handle, name, name_len, API_HOST_SOURCE, &copy);
}

cn_status cn_bind_sink(cn_stmt handle, const char *name, uint64_t name_len, const cn_sink *sink)
{
    if (sink == nullptr) return CN_ERR_ARGUMENT;
    cn_sink copy = {0};
    CN_TRY(host_struct_copy(sink, &copy, sizeof copy));
    if (copy.write == nullptr || copy.finish == nullptr) return CN_ERR_ARGUMENT;
    return host_bind(handle, name, name_len, API_HOST_SINK, &copy);
}
