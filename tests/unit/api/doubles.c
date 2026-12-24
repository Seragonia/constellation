/* Test doubles for calls whose layers are not built yet: the per-database engine (ckpt) and the machine size. */
#include "api_test.h"

struct api_double api_double;

cn_status api_engine_open(struct mem_runtime *, struct sch *, buf_pool *, const char *path, uint64_t path_len,
                          const cn_open_options *options, struct api_engine **out, struct cn_recovery_info *recovery,
                          struct base_error *error)
{
    *out = nullptr;
    api_double.last_options = *options;
    api_double.last_in_memory = path == nullptr;
    (void)path_len;
    if (api_double.on_open != nullptr) api_double.on_open();
    if (api_double.engine_fail != CN_OK) {
        cn_status status = base_error_set(error, api_double.engine_fail, 0, "engine double refused the open");
        error->phase = CN_PHASE_OPEN;
        error->position = 77;
        return status;
    }
    static struct api_engine engines[64];
    for (uint32_t i = 0; i < 64; i++) {
        if (!engines[i].attached) {
            engines[i].attached = true;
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
    engine->attached = false;
    api_double.engines_open--;
}

void api_engine_maintain(struct api_engine *) {}

cn_status api_engine_begin(struct api_engine *engine, uint32_t flags, const _Atomic uint32_t *cancel, struct txn **out)
{
    return txn_begin(ckpt_txn_mgr(engine->ckpt), flags, cancel, engine->busy_timeout_ms, out);
}

void api_engine_pages(struct api_engine *, uint64_t *file_pages, uint64_t *free_pages)
{
    *file_pages = *free_pages = 0;
}

bool api_engine_maint_busy(struct api_engine *)
{
    return false;
}

void api_engine_delta(struct api_engine *, uint64_t *bytes, uint64_t *cap, uint64_t *tasks)
{
    *bytes = *cap = *tasks = 0;
}

void api_engine_health(struct api_engine *, struct cn_db_health *out)
{
    out->corruption_page = 9;
}

struct sch_owner *api_engine_owner(struct api_engine *)
{
    return nullptr;
}

cn_status os_machine(uint64_t *physical_bytes, uint32_t *physical_cores)
{
    *physical_bytes = 1ull << 30;
    *physical_cores = 2;
    return CN_OK;
}
