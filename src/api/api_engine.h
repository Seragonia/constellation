/* The per-database engine that the api owns: buf, tmp, log, txn, store and ckpt of one open database. */
#ifndef CN_API_ENGINE_H
#define CN_API_ENGINE_H

#include "alg.h"
#include "base.h"
#include "buf.h"
#include "ckpt.h"
#include "constellation.h"
#include "io.h"
#include "mem.h"
#include "os.h"
#include "store.h"
#include "tmp.h"

struct exec_funcs;
struct sch;

/* What one open takes in accounts beside its tables, as part of the minimum limit: the engine's, name interning's, the
 * job table's, one prepared statement's at its minimum of 1, and the builder's that holds its text while it is prepared
 * in pieces, also 1. */
enum : uint32_t {
    API_ENGINE_ACCOUNT_WANT = 8,
    API_DB_ACCOUNT_SLABS = API_ENGINE_ACCOUNT_WANT + STORE_INTERN_SLABS + ALG_JOB_TABLE_SLABS + 2
};

enum : uint32_t { ENGINE_PATH_MAX = 32768 };

enum : uint32_t { API_TMPL_PAGES = 64, API_TMPL_PAGE_BUCKETS = 1024 };

/* The statement templates of one database (api_template.c): records chained in buckets, with the buckets in pages made
 * on demand. add serializes an add (check, compile and store) and ranks below lock, which guards the pages and the
 * count. */
struct api_templates {
    os_mutex add;
    os_mutex lock;
    struct api_tmpl **pages[API_TMPL_PAGES];
    struct api_tmpl *first, *last; /* in the order they were added */
    uint64_t count;
};

/* The host registrations of one database (api_host.c). Each is in its own chunk of the database's account and is kept
 * until close, because the function registry's entries point into it. lock serializes registrations. */
struct api_hosts {
    os_mutex lock;
    struct api_host *first;
};

/* One open database. Everything is set by api_engine_open and constant until api_engine_close, so statements read the
 * fields without a lock. */
struct api_engine {
    struct mem_runtime *mem;
    struct sch *sch;
    buf_pool *pool;
    mem_account account; /* the database's: this object, the temp space and the function registry */
    mem_chunk chunk;
    os_file *file;
    os_dir *made_dir; /* during an open that created the file: its directory, to take the name back if the open fails */
    os_dir *temp_parent;
    os_dir *temp_dir; /* the private directory of the temp file, and of an in-memory database's file */
    os_file *temp_file;
    os_file *temp_owner; /* the owner record in temp_dir, held locked until close */
    struct tmp_space *temp;
    struct ckpt *ckpt;
    struct exec_funcs *funcs;
    struct exec_adj_cache adjacency;
    struct base_events *events; /* the observation ring, one slab of the database's account */
    mem_slab events_slab;
    struct alg_env alg; /* exec_ctx.host of every statement */
    struct io_fs fs;    /* exec_ctx.fs of every statement; its grants change under its own lock */
    struct io_fs no_fs; /* exec_ctx.fs of a restricted connection's own statements: IO_FS_RESTRICTED */
    struct api_templates templates;
    struct api_hosts hosts;
    uint32_t threads;
    uint32_t busy_timeout_ms;
    cn_open_options options;
    char *path_buffer; /* the open's scratch, reused for alias lookups */
    uint8_t slot;      /* the file's pool slot */
    bool attached;
    bool read_only;
    bool creation_unverified;
    bool in_memory; /* its file is held to temp_max_bytes, and its disk full is CN_ERR_TEMP_FULL */
    bool jobs_open;
    _Atomic uint32_t opt_flags; /* opt_env.flags of every compile; set by tests only */
    struct engine_maint *maint; /* the maintenance task's state; null for a read-only open */
    uint8_t db_id[16];
    char temp_name[72]; /* cn-<db_id hex>-<random hex> */
};

/* db.grammar(language), the procedure cn_grammar_export runs. */
[[nodiscard]] cn_status api_grammar_register(struct exec_funcs *funcs);

/* path null: in-memory. Runs recovery and fills *recovery. On failure nothing stays open and error names the cause (an
 * unreadable log block in its position, phase CN_PHASE_OPEN). Host thread. */
[[nodiscard]] cn_status api_engine_open(struct mem_runtime *mem, struct sch *sch, buf_pool *pool, const char *path,
                                        uint64_t path_len, const cn_open_options *options, struct api_engine **out,
                                        struct cn_recovery_info *recovery, struct base_error *error);
/* Clean close: checkpoints when it can, then closes the file and releases the lock whatever the checkpoint did. Any
 * host thread, after the last statement of the database has ended. */
void api_engine_close(struct api_engine *engine);
/* After a commit, any thread: starts the maintenance task (drain, trim, purge; 05-tree.md) when the delta is above
 * its cap, or to release freed pages and purge after a checkpoint, and none runs. A task that cannot start or be
 * admitted at once is left to the next commit. */
void api_engine_maintain(struct api_engine *engine);
/* txn_begin under the engine's busy timeout. A writer refused because a drain found the disk full asks for one more
 * maintenance task, so space freed since then reopens the gate without waiting for a commit no writer can make. */
[[nodiscard]] cn_status api_engine_begin(struct api_engine *engine, uint32_t flags, const _Atomic uint32_t *cancel,
                                         struct txn **out);
/* Test hook: the delta's bytes and cap, and the draining maintenance tasks started so far. */
void api_engine_delta(struct api_engine *engine, uint64_t *bytes, uint64_t *cap, uint64_t *tasks);
/* Test hook: the number of pages in the file, and how many of them are free for ordinary writes. */
void api_engine_pages(struct api_engine *engine, uint64_t *file_pages, uint64_t *free_pages);
/* The owner of the maintenance task, which also ends transactions: it needs no free place in the owner table. */
struct sch_owner *api_engine_owner(struct api_engine *engine);
/* Test hook: whether a maintenance task runs. */
bool api_engine_maint_busy(struct api_engine *engine);
/* Halt status, background check state and corruption record. Never blocks. */
void api_engine_health(struct api_engine *engine, struct cn_db_health *out);
/* The locks of the templates, set up right after the engine object exists. api_engine_close tears them down before the
 * temp space closes, dropping the streams of the templates still registered. */
void api_templates_open(struct api_engine *engine);
void api_templates_close(struct api_engine *engine);
void api_hosts_open(struct api_engine *engine);
void api_hosts_close(struct api_engine *engine);
#endif
