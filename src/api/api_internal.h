/* Private to api/: the runtime, the handle table and the objects behind the public handles. */
#ifndef CN_API_INTERNAL_H
#define CN_API_INTERNAL_H

#include "api_engine.h"

/* Test hook: api_engine_delta of an open database. */
cn_status api_db_delta(cn_db handle, uint64_t *bytes, uint64_t *cap, uint64_t *tasks);
cn_status api_db_pages(cn_db handle, uint64_t *file_pages, uint64_t *free_pages);
cn_status api_db_maint_busy(cn_db handle, bool *busy);
/* Test hook: the function registry of an open database, to which a test adds a procedure that statements then call. */
cn_status api_db_funcs(cn_db handle, struct exec_funcs **out);
/* Test hook: opt_env.flags of the statements compiled from now on. */
cn_status api_db_opt_flags(cn_db handle, uint32_t flags);
/* Test hook: checkpoint layer of open database. */
cn_status api_db_ckpt(cn_db handle, struct ckpt **out);
#include "base.h"
#include "constellation.h"
#include "mem.h"
#include "os.h"
#include "sch.h"

/* Handle value: slot index (bits 0-19), kind (20-23), generation (24-63). */
enum : uint32_t { API_SLOT_BITS = 20, API_SLOTS_MAX = (1u << API_SLOT_BITS) - 1 };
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

/* A member of a ring under the runtime lock; null links: in none. */
struct api_link {
    struct api_link *prev, *next;
};

/* The open options after defaults; also what a later open must match. */
struct api_open {
    const char *path;        /* null for an in-memory database */
    cn_open_options options; /* busy_timeout_ms resolved, memory_limit and threads resolved */
};

struct api_db {
    struct api_db *next;
    uint32_t handles;
    struct api_engine *engine;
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
    struct txn *txn;  /* the transaction cn_begin opened, or null: autocommit */
    uint64_t txn_seq; /* counts cn_begin's transactions: a batch knows whether its own is still open */
    uint64_t snapshot_deadline_ns;
    bool retry_edits;
    bool txn_read_only;    /* that transaction's */
    bool dead;             /* a commit ended CN_COMMIT_UNKNOWN: only cn_disconnect is left */
    struct api_link views; /* with the runs whose batches read at its read-only transaction (api_stmt.c) */
    struct api_graph_name gql_graph;
};

struct api_runtime {
    mem_runtime *mem;
    struct sch *sch;
    buf_pool *pool; /* one for every database of the runtime */
    uint32_t threads;
    uint32_t scope;
    uint32_t db_count;
    struct api_db *files; /* under the open lock */
    uint64_t limit;
    /* The OS layer's file and directory pool blocks past the first. */
    mem_account os_account;
    mem_account cli_account;       /* the CLI's account, 0 unless the CLI enabled it (api_cli.h) */
    uint32_t cli_extra;            /* slabs the CLI's account grew beyond its initial grant */
    _Atomic uint64_t result_slabs; /* slabs of result batches and Arrow arrays the host holds */
    _Atomic uint32_t park_turn;    /* odd while a waiting admission looks for an idle result to park */
    os_mutex lock;                 /* the free list, the object pools and the read-only view rings */
    struct api_slot *pages[API_PAGES_MAX];
    uint32_t page_count;
    uint32_t slot_count;
    uint32_t free_head, free_tail; /* oldest freed first; UINT32_MAX when empty */
    uint64_t gen_max;              /* highest generation issued */
    mem_pool dbs, conns;
};

/* The highest generation any runtime of this process has issued. The next table starts above it. */
extern _Atomic uint64_t api_gen_floor;

/* Nonzero while the calling thread runs a host callback (provider, allocator, poll). Every entry point then refuses. */
extern thread_local uint32_t api_t_callback_depth;

/* Used by every entry point but cn_open. CN_ERR_MISUSE on a worker or inside a callback, CN_ERR_FORKED in a child,
 * CN_ERR_HANDLE_CLOSED with no runtime. On CN_OK the caller must call api_leave. */
[[nodiscard]] cn_status api_enter(struct api_runtime **out);
/* What a failed api_enter means, for the caller's message. */
const char *api_enter_text(cn_status status);
void api_leave(void);
/* Test harness only: closes every live handle, leaves first. */
void api_test_close_all(void);

/* Takes a reference on a live handle of kind that is not closing, and sets *object. CN_ERR_HANDLE_CLOSED otherwise. */
[[nodiscard]] cn_status api_acquire(struct api_runtime *runtime, uint64_t handle, uint8_t kind, void **object);
/* Drops one reference of the slot. The last one destroys the object and frees the slot. */
void api_release(struct api_runtime *runtime, uint32_t slot);
/* The first live object of kind at or after *slot, with a reference on *slot that the caller releases; else null. */
void *api_acquire_from(struct api_runtime *runtime, uint8_t kind, uint32_t *slot);
static inline uint32_t api_slot_of(uint64_t handle)
{
    return (uint32_t)(handle & API_SLOTS_MAX);
}
/* A new handle with one reference, which also holds a reference on parent (UINT32_MAX: none). CN_ERR_BUSY when the
 * table is full. */
[[nodiscard]] cn_status api_handle_new(struct api_runtime *runtime, uint8_t kind, void *object, uint32_t parent,
                                       uint64_t *out);
/* A free slot taken for a handle published later, so that publication cannot fail for want of one; CN_ERR_BUSY when
 * the table is full. api_slot_unreserve gives back a slot never published. */
[[nodiscard]] cn_status api_slot_reserve(struct api_runtime *runtime, uint32_t *slot);
void api_slot_unreserve(struct api_runtime *runtime, uint32_t slot);
/* api_handle_new in a reserved slot; CN_ERR_HANDLE_CLOSED, the slot given back, when parent's root is closing. */
[[nodiscard]] cn_status api_handle_publish(struct api_runtime *runtime, uint32_t slot, uint8_t kind, void *object,
                                           uint32_t parent, uint64_t *out);
/* Idempotent close: the first call sets closing, runs on_close and drops the owner's reference. */
cn_status api_handle_close(uint64_t handle, uint8_t kind, void (*on_close)(struct api_runtime *runtime, void *object));
/* api_builder.c: a statement or template builder, freed with its handle. */
void api_builder_destroy(struct api_runtime *runtime, void *object);
/* api_health.c. The first submits the full check as an algo job, at the end of a read-write open whose root records
 * corruption. The second fills the check's fields of cn_db_health from that job, which is dropped once it ends. */
void api_health_start(cn_db handle, struct api_db *database);
void api_health_read(cn_db handle, struct api_db *database, struct cn_db_health *out);
/* The runtime that calls may use, or null when none is open. */
struct api_runtime *api_runtime_live(void);
/* Whether this is a child forked while its parent's runtime was starting, live or ending. The runtime's memory is then
 * not in this process. */
bool api_forked(void);
struct api_slot *api_slot_at(struct api_runtime *runtime, uint32_t slot);

cn_status api_table_init(struct api_runtime *runtime, uint64_t gen_floor);
void api_table_deinit(struct api_runtime *runtime);
/* Bytes of the table and the object pools for an arena of arena_slabs with statements_max statements, for mem's fixed
 * tables. */
uint64_t api_table_bytes(uint32_t arena_slabs, uint32_t statements_max);

/* Per-kind destruction, run by the thread that drops the last reference. */
void api_db_destroy(struct api_runtime *runtime, struct api_db *database);
void api_conn_destroy(struct api_runtime *runtime, struct api_conn *conn);
void api_graph_clear(struct api_runtime *runtime, struct api_graph_name *name);
/* Rolls back the transaction that a closing connection left open. */
void api_conn_txn_drop(struct api_runtime *runtime, struct api_conn *conn);
void api_stmt_destroy(struct api_runtime *runtime, void *object);
void api_result_destroy(struct api_runtime *runtime, void *object);
void api_batch_destroy(struct api_runtime *runtime, void *object);
void api_reader_destroy(void *object);
void api_lob_destroy(struct api_runtime *runtime, void *object);

/* The sizes store_open takes: one maintenance claim per kind of background task, and the catalog cache of
 * 01-memory.md. */
enum : uint32_t { API_CLAIM_SLOTS = 4 };
static inline uint32_t api_cat_entries(uint32_t arena_slabs)
{
    uint32_t entries = 256;
    while (entries < 65536 && entries * 2 <= arena_slabs) entries *= 2;
    return entries;
}

/* Host thread: runs turn as one worker task of its own owner and returns its status. */
[[nodiscard]] cn_status api_task_run(struct sch *sch, sch_turn_fn *turn, void *state);
/* buf_account_open for a host thread: if there are only dirty pages holding the slabs that the cache grew from, a
 * worker task writes the dirty pages and opens the account; if statements hold the slabs or an admission waits, the
 * account is admitted through the statement queue until busy_timeout_ms (UINT32_MAX: no limit), then CN_ERR_BUSY. For
 * a non-null conn, a cancel of its call ends the wait, and so does CN_ERR_BUSY once its own accounts hold the slabs. */
[[nodiscard]] cn_status api_account_open(struct api_runtime *runtime, uint32_t busy_timeout_ms,
                                         const struct api_conn *conn, uint32_t min_slabs, uint32_t want_slabs,
                                         mem_account *out);

/* Enters the runtime and takes a reference on handle's object. A refusal holds nothing and sets error (may be null),
 * with the text closed for a handle that is not live. */
[[nodiscard]] cn_status api_object_begin(uint64_t handle, uint8_t kind, const char *closed,
                                         struct api_runtime **runtime, void **object, struct base_error *error);
void api_object_end(struct api_runtime *runtime, uint64_t handle);

/* Host thread: one turn of the wait, begun at since_ns, of a queued admission. Holders that run answer its shrink
 * requests; past ADMIT_PARK_NS an open result nobody is reading is parked for it. True once the results of conn have
 * nothing left to give. */
bool api_admission_wait(struct api_runtime *runtime, const struct api_conn *conn, const struct mem_admission *queue,
                        uint64_t since_ns);

/* A call on a connection: CN_ERR_BUSY_CONNECTION while another runs. Publishes a new call_seq with the cancel bit
 * clear. api_call_end clears the running bit, so a late cn_cancel reaches nothing. */
[[nodiscard]] cn_status api_call_begin(struct api_conn *conn);
void api_call_end(struct api_conn *conn);

/* The entry of a call on a connection, statement or result handle: the runtime, the reference, and the connection's
 * single call. */
struct api_call {
    struct api_runtime *runtime;
    void *object;
    struct api_conn *conn;
    uint32_t slot;
};
[[nodiscard]] cn_status api_call_open(struct api_call *call, uint64_t handle, uint8_t kind, struct base_error *error);
void api_call_close(struct api_call *call);

/* Copies an engine error into caller memory (null: dropped) and returns its code. */
cn_status api_error_out(cn_error *out, const struct base_error *error);
/* The end of a call that status tells of: message stands in for a failure no layer put into words. */
cn_status api_error_end(cn_error *out, struct base_error *error, cn_status status, const char *message);

/* Output struct: zeroes the caller's struct_size bytes. CN_ERR_ARGUMENT for a null out or a size below 4. */
[[nodiscard]] cn_status api_out_begin(void *out, uint32_t *struct_size);

#endif
