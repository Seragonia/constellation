/* The per-database engine the api owns: buf, tmp, log, txn, store and ckpt of one open database. */
#ifndef CN_API_ENGINE_H
#define CN_API_ENGINE_H

#include "base.h"
#include "constellation.h"

struct api_engine;
struct mem_runtime;
struct sch;

/* path null: in-memory. Runs recovery and fills *recovery; on failure nothing stays open and error names the cause
 * (an unreadable log block in its position, phase CN_PHASE_OPEN). Host thread. */
[[nodiscard]] cn_status api_engine_open(struct mem_runtime *mem, struct sch *sch, const char *path, uint64_t path_len,
                                        const cn_open_options *options, struct api_engine **out,
                                        struct cn_recovery_info *recovery, struct base_error *error);
/* Clean close: checkpoints when it can, then closes the file and releases the lock whatever the checkpoint did. Any
 * host thread, after the last statement of the database ended. */
void api_engine_close(struct api_engine *engine);
/* Halt status, background check state and corruption record; never blocks. */
void api_engine_health(struct api_engine *engine, struct cn_db_health *out);

#endif
