/* cn_bind_source and cn_bind_sink: the host's callbacks copied onto the statement's parameter, which the next execution
 * carries with its values. The callbacks are not called here. */
#include "api_stmt.h"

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
    if (source == nullptr || source->read == nullptr) return CN_ERR_ARGUMENT;
    return host_bind(handle, name, name_len, API_HOST_SOURCE, source);
}

cn_status cn_bind_sink(cn_stmt handle, const char *name, uint64_t name_len, const cn_sink *sink)
{
    if (sink == nullptr || sink->write == nullptr || sink->finish == nullptr) return CN_ERR_ARGUMENT;
    return host_bind(handle, name, name_len, API_HOST_SINK, sink);
}
