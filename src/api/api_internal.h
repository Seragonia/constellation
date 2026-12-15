/* Private to api/: the runtime, the handle table and the objects behind the public handles. */
#ifndef CN_API_INTERNAL_H
#define CN_API_INTERNAL_H

#include "api_engine.h"

/* Test hook: api_engine_delta of an open database. */
cn_status api_db_delta(cn_db handle, uint64_t *bytes, uint64_t *cap, uint64_t *tasks);
cn_status api_db_pages(cn_db handle, uint64_t *file_pages, uint64_t *free_pages);
cn_status api_db_maint_busy(cn_db handle, bool *busy);
/* Test hook: the function registry of an open database, where a test adds a procedure that statements then call. */
cn_status api_db_funcs(cn_db handle, struct exec_funcs **out);
/* Test hook: the checkpoint layer of an open database. */
cn_status api_db_ckpt(cn_db handle, struct ckpt **out);
#include "base.h"
#include "constellation.h"
#include "mem.h"
#include "os.h"
#include "sch.h"

/* Handle value: slot index (bits 0-19), kind (20-23), generation (24-63). */
enum : uint32_t { API_SLOT_BITS = 20, API_KIND_BITS = 4, API_SLOTS_MAX = (1u << API_SLOT_BITS) - 1 };
enum : uint64_t { API_GEN_MAX = (1ull << 40) - 1, API_CLOSING = 1, API_REF = 2, API_REFS = ((1ull << 23) - 1) << 1 };
#define API_HANDLE(slot, kind, gen) ((uint64_t)(slot) | (uint64_t)(kind) << API_SLOT_BITS | (gen) << 24)

/* State word of a slot: generation (bits 24-63), references (1-23), closing (bit 0). A free slot has no reference. */
struct api_slot {
    _Atomic uint64_t state;
    void *object;
    uint32_t parent; /* slot index of the parent, or UINT32_MAX */
    uint32_t next_free;
    uint8_t kind;
    uint8_t pad[7];
};
static_assert(sizeof(struct api_slot) == 32);

enum : uint32_t { API_SLOTS_PER_PAGE = MEM_SLAB_BYTES / sizeof(struct api_slot), API_PAGES_MAX = 512 };

/* The open options after defaults; also what a later open must match. */
struct api_open {
    const char *path; /* null for an in-memory database */
    uint64_t path_len;
    cn_open_options options; /* busy_timeout_ms resolved, memory_limit and threads resolved */
};

struct api_db {
    struct api_db *next;
    uint32_t handles;
    struct api_engine *engine;
    uint32_t busy_timeout_ms;
    uint32_t file_access;
    struct cn_recovery_info recovery;
    _Atomic uint64_t check_job; /* the background check's algo job while it runs, else 0 */
    _Atomic uint64_t check_problems;
    _Atomic uint32_t check_state; /* CN_HEALTH_CHECK_* */
    uint64_t check_mark;          /* the corruption record's mark when the check was submitted */
};

struct api_graph_name {
    mem_chunk chunk;
    uint8_t **pieces;
    uint64_t len;
};

/* cancel: call_seq << 2 | running << 1 | cancelled. */
enum : uint32_t { API_CANCELLED = 1, API_RUNNING = 2, API_SEQ_SHIFT = 2 };
struct api_conn {
    _Atomic uint32_t cancel;
    _Atomic uint32_t busy;
    _Atomic uint32_t state; /* CN_PROGRESS_* */
    _Atomic uint32_t restrict_mode;
    uint32_t db_slot;
    uint32_t interrupt_ms;
    cn_poll_fn poll;
    void *poll_ctx;
    _Atomic uint64_t call_start_ns;
    struct txn *txn;    /* the transaction cn_begin opened, or null: autocommit */
    uint64_t txn_seq;   /* counts cn_begin's transactions: a batch knows whether its own is still open */
    uint64_t snapshot_deadline_ns;
    bool retry_edits;
    bool txn_read_only; /* that transaction's */
    bool dead;          /* a commit ended CN_COMMIT_UNKNOWN: only cn_disconnect is left */
    struct api_graph_name gql_graph;
};

struct api_runtime {
    mem_runtime *mem;
    struct sch *sch;
    buf_pool *pool; /* one for every database of the runtime */
    uint32_t pid;
    uint32_t threads;
    uint32_t scope;
    uint32_t db_count;
    struct api_db *files; /* under the open lock */
    uint64_t limit;
    mem_account cli_account; /* the CLI's account, 0 unless the CLI enabled it (api_cli.h) */
    uint32_t cli_extra;      /* slabs the CLI's account grew beyond its initial grant */
    _Atomic uint64_t result_slabs; /* slabs of result batches and Arrow arrays the host holds */
    os_mutex lock; /* the free list and the object pools */
    struct api_slot *pages[API_PAGES_MAX];
    uint32_t page_count;
    uint32_t slot_count;
    uint32_t free_head, free_tail; /* oldest freed first; UINT32_MAX when empty */
    uint64_t gen_max;              /* highest generation issued */
    mem_pool dbs, conns;
};

/* The highest generation any runtime of this process issued; the next table starts above it. */
extern _Atomic uint64_t api_gen_floor;

/* Nonzero while the calling thread runs a host callback (provider, allocator, poll): every entry point refuses. */
extern thread_local uint32_t api_t_callback_depth;

/* Every entry point but cn_open: CN_ERR_MISUSE on a worker or inside a callback, CN_ERR_FORKED in a child,
 * CN_ERR_HANDLE_CLOSED with no runtime. On CN_OK the caller must call api_leave. */
[[nodiscard]] cn_status api_enter(struct api_runtime **out);
void api_leave(void);
/* Test harness only: closes every live handle, leaves first. */
void api_test_close_all(void);

/* Takes a reference on a live, not closing handle of kind; *object set. CN_ERR_HANDLE_CLOSED otherwise. */
[[nodiscard]] cn_status api_acquire(struct api_runtime *runtime, uint64_t handle, uint8_t kind, void **object);
/* Drops one reference of the slot; the last one destroys the object and frees the slot. */
void api_release(struct api_runtime *runtime, uint32_t slot);
static inline uint32_t api_slot_of(uint64_t handle)
{
    return (uint32_t)(handle & API_SLOTS_MAX);
}
/* A new handle with one reference, holding one on parent (UINT32_MAX: none); CN_ERR_BUSY when the table is full. */
[[nodiscard]] cn_status api_handle_new(struct api_runtime *runtime, uint8_t kind, void *object, uint32_t parent,
                                       uint64_t *out);
/* Idempotent close: the first call sets closing, runs on_close and drops the owner's reference. */
cn_status api_handle_close(uint64_t handle, uint8_t kind, void (*on_close)(struct api_runtime *runtime, void *object));
/* api_builder.c: a statement or template builder, freed with its handle. */
void api_builder_destroy(struct api_runtime *runtime, void *object);
/* api_health.c: at the end of a read-write open whose root records corruption, the full check submitted as an algo
 * job; and the check's fields of cn_db_health, read from the job, which is dropped once it ends. */
void api_health_start(cn_db handle, struct api_db *database);
void api_health_read(cn_db handle, struct api_db *database, struct cn_db_health *out);
/* The runtime calls may use, null when none is open. */
struct api_runtime *api_runtime_live(void);
struct api_slot *api_slot_at(struct api_runtime *runtime, uint32_t slot);

cn_status api_table_init(struct api_runtime *runtime, uint64_t gen_floor);
void api_table_deinit(struct api_runtime *runtime);
/* Bytes of the table and the object pools at an arena of arena_slabs with statements_max statements, for mem's fixed
 * tables. */
uint64_t api_table_bytes(uint32_t arena_slabs, uint32_t statements_max);
uint32_t api_connections_max(uint32_t arena_slabs);

/* Per-kind destruction, run by the thread that drops the last reference. */
void api_db_destroy(struct api_runtime *runtime, struct api_db *database);
void api_conn_destroy(struct api_runtime *runtime, struct api_conn *conn);
void api_graph_clear(struct api_runtime *runtime, struct api_graph_name *name);
/* Rolls back the transaction a closing connection left open. */
void api_conn_txn_drop(struct api_runtime *runtime, struct api_conn *conn);
void api_stmt_destroy(struct api_runtime *runtime, void *stmt);
void api_result_destroy(struct api_runtime *runtime, void *result);
void api_batch_destroy(struct api_runtime *runtime, void *batch);
void api_reader_destroy(struct api_runtime *runtime, void *reader);
void api_lob_destroy(struct api_runtime *runtime, void *lob);

/* store_open's sizes: one maintenance claim per kind of background task, and the catalog cache of 01-memory.md. */
enum : uint32_t { API_CLAIM_SLOTS = 4 };
static inline uint32_t api_cat_entries(uint32_t arena_slabs)
{
    uint32_t entries = 256;
    while (entries < 65536 && entries * 2 <= arena_slabs) entries *= 2;
    return entries;
}

/* Host thread: runs turn as one worker task of its own owner and returns its status. */
[[nodiscard]] cn_status api_task_run(struct sch *sch, sch_turn_fn *turn, void *state);
/* buf_account_open for a host thread: when only dirty pages hold the slabs the cache grew into, a worker task writes
 * them and opens the account. */
[[nodiscard]] cn_status api_account_open(struct api_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs,
                                         mem_account *out);

/* A call on a connection: CN_ERR_BUSY_CONNECTION while another runs; publishes a new call_seq with the cancel bit
 * clear. api_call_end clears the running bit, so a late cn_cancel reaches nothing. */
[[nodiscard]] cn_status api_call_begin(struct api_conn *conn);
void api_call_end(struct api_conn *conn);

/* Copies an engine error into caller memory (null: dropped) and returns its code. */
cn_status api_error_out(cn_error *out, const struct base_error *error);

/* Output struct: zeroes the caller's struct_size bytes; CN_ERR_ARGUMENT for a null out or a size below 4. */
[[nodiscard]] cn_status api_out_begin(void *out, uint32_t *struct_size);

#endif
