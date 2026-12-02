/* Test doubles for calls whose layers are not built yet: the per-database engine (ckpt) and the machine size. */
#include "api_test.h"

struct api_engine {
    uint32_t id;
};

struct api_double api_double;

cn_status api_engine_open(struct mem_runtime *, struct sch *, const char *path, uint64_t path_len,
                          const cn_open_options *options, struct api_engine **out, struct cn_recovery_info *recovery,
                          struct base_error *error)
{
    *out = nullptr;
    api_double.last_options = *options;
    api_double.last_in_memory = path == nullptr;
    (void)path_len;
    if (api_double.engine_fail != CN_OK) {
        cn_status status = base_error_set(error, api_double.engine_fail, 0, "engine double refused the open");
        error->phase = CN_PHASE_OPEN;
        error->position = 77;
        return status;
    }
    static struct api_engine engines[64];
    for (uint32_t i = 0; i < 64; i++) {
        if (engines[i].id == 0) {
            engines[i].id = i + 1;
            recovery->batches = 5;
            api_double.engines_open++;
            *out = &engines[i];
            return CN_OK;
        }
    }
    return base_error_set(error, CN_ERR_BUSY, 0, "engine double full");
}

void api_engine_close(struct api_engine *engine)
{
    engine->id = 0;
    api_double.engines_open--;
}

void api_engine_health(struct api_engine *, struct cn_db_health *out)
{
    out->check_state = CN_HEALTH_CHECK_CLEAN;
    out->corruption_page = 9;
}

cn_status os_machine(uint64_t *physical_bytes, uint32_t *physical_cores)
{
    *physical_bytes = 1ull << 30;
    *physical_cores = 2;
    return CN_OK;
}
