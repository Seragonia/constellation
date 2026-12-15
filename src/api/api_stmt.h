/* Private to api/: the objects behind statement, result, batch and value-reader handles. */
#ifndef CN_API_STMT_H
#define CN_API_STMT_H

#include "api_arrow.h"
#include "api_internal.h"
#include "exec.h"
#include "lang.h"
#include "opt.h"
#include "pc.h"

enum : uint32_t {
    API_TEXT_PIECE = 32768,
    API_PARAM_BYTES = FMT_INLINE_VALUE_MAX + 8,
    API_HELD_MAX = 2,      /* result batches of a writing statement kept in memory before the spool */
    API_RUN_OVERHEAD = 5,  /* control, the large-value table, the compile window or two held batches */
    API_RUN_WANT = 64,     /* slabs asked for one execution */
    API_AUX_COLS = 6,      /* typed column copies one batch can hold */
    API_READER_DEPTH = 336, /* a 1,000-byte value nests no deeper */
    API_PARAM_BY_NAME = UINT32_MAX /* a bind that finds its parameter by name, not by index */
};

struct api_lob;
struct api_writer;

/* One piece of a list: its bytes follow the header in the chunk that holds it. */
struct api_piece {
    struct api_piece *next;
    uint32_t len;
};

/* A list of pieces in order; len is the sum of their lengths. A name is kept so, as it may be of any length. */
struct api_pieces {
    struct api_piece *first, *last;
    uint64_t len;
};

/* Adds a piece of n bytes, at most API_TEXT_PIECE, at the end of list, allocated in chunk, whose account's grant grows
 * as far as the runtime allows; *room is its bytes. CN_ERR_MEMORY_LIMIT when it cannot grow. */
[[nodiscard]] cn_status api_pieces_add(mem_runtime *runtime, mem_chunk *chunk, struct api_pieces *list, uint32_t n,
                                       uint8_t **room);
/* Whether list holds exactly the len bytes at bytes. */
bool api_pieces_equal(const struct api_pieces *list, const uint8_t *bytes, uint64_t len);
/* Copies at most cap bytes of list from offset, at most its length, to dst; the bytes copied. */
uint32_t api_pieces_copy(const struct api_pieces *list, uint64_t offset, uint8_t *dst, uint32_t cap);

/* n zeroed records of size bytes in pages of one chunk allocation each, so a table of any length needs no larger
 * contiguous memory. */
struct api_table {
    void **pages;
    uint32_t per_page, size;
};
/* bytes zeroed bytes of chunk (at most MEM_CHUNK_ALLOC_MAX), its account's grant grown as far as the runtime allows;
 * CN_ERR_MEMORY_LIMIT past that. */
[[nodiscard]] cn_status api_chunk_alloc(mem_runtime *runtime, mem_chunk *chunk, uint32_t bytes, void **out);
[[nodiscard]] cn_status api_table_alloc(mem_runtime *runtime, mem_chunk *chunk, uint64_t n, uint32_t size,
                                        struct api_table *out);
static inline void *api_table_at(const struct api_table *table, uint32_t i)
{
    return (uint8_t *)table->pages[i / table->per_page] + (size_t)(i % table->per_page) * table->size;
}
#define API_PARAM(owner, i) (*(struct api_param *)api_table_at(&(owner)->params, (i)))
#define API_COL(run, i)     (*(struct api_column *)api_table_at(&(run)->cols, (i)))

/* A parameter: its name from the compile, and the encoding of the value bound last, value null while unbound. A host
 * source or sink bound by cn_bind_source or cn_bind_sink is kept in host, copied with the parameter, while value is
 * null. A stream bound by cn_bind_arrow_source moves to the run that executes next: release is null once it moved. */
struct api_lit_apply;
enum : uint8_t { API_HOST_NONE, API_HOST_SOURCE, API_HOST_SINK, API_HOST_ARROW };
struct api_param {
    struct api_pieces name;
    uint8_t *value;
    uint32_t value_len;
    struct api_writer *writer; /* the writer of this parameter, open or last used; null until one is made */
    /* The RDF literals of value, n_literals of them: a temp large value of records, each the u64 offset of a datatype
     * id in the encoding (in the large value's content for a large one), the u16 length of its IRI and the IRI. Each
     * run interns the IRIs in its transaction and writes the ids into its own copy. */
    lob_loc literals;
    uint64_t n_literals;
    struct api_lit_apply *apply; /* a run's copy: the writing in progress, kept across CN_WAIT */
    bool literals_done;          /* a run's copy: every id is in place */
    uint8_t host_kind;
    union {
        cn_source source;
        cn_sink sink;
        struct ArrowArrayStream arrow;
    } host;
};

/* The plan of the statement's last compile, kept for its next executions: the compile arena's pages in the
 * statement's own memory, valid for one catalog version, graph and vector of parameter types, and for one set of
 * parameter values when the plan's shape depends on them. */
struct api_plan {
    uint8_t **pages;
    uint64_t cap_pages;
    struct plan_arena_image image;
    plan_ref logical, physical;
    uint64_t catalog_version, graph, key;
    uint64_t fresh_snapshot; /* with fresh_known: the snapshot its counts were last read at */
    uint64_t fresh_txn;      /* the writing transaction that read them last, 0 for none */
    uint64_t fresh_gap;      /* executions from that check to its next in the same transaction: 1, 2, 4, ... */
    uint64_t fresh_left;     /* of them, those still to run without a check */
    bool valid, value_keyed, read_only;
    bool fresh_known; /* the last count check ran in a transaction that had written nothing */
};

struct api_stmt {
    struct api_conn *conn;
    struct api_engine *engine;
    uint32_t conn_slot;
    uint32_t lang;
    uint32_t flags;
    mem_account account;
    mem_chunk chunk;
    uint8_t **pieces; /* API_TEXT_PIECE bytes each, just the first for a spilled text */
    struct tmp_stream tail;
    uint64_t text_len;
    struct api_table params; /* struct api_param */
    uint32_t n_params;
    bool read_only; /* what the last compile proved */
    bool from_template; /* keeps the database's file access on a restricted connection */
    _Atomic uint32_t result_open;
    struct api_plan plan;
    uint64_t compiles;    /* executions that compiled their plan */
    uint64_t ops[2];      /* the operators of the last compiled plan, one bit per plan_op */
    uint32_t credit;      /* result batches a run may hold, 0 for the default */
    uint32_t tickets;     /* scheduler tickets of a run, 0 for the default */
    uint64_t timeout_ms;  /* CN_STMT_TIMEOUT_MS, 0 for none */
    uint32_t explain_grant_slabs; /* CN_STMT_EXPLAIN_GRANT_BYTES in slabs, 0 for the admission preview */
    struct api_lob *lobs; /* temp large values of the parameters bound by writers, given back at destroy */
    struct lang_actions gql; /* a GQL program's transaction and session commands, from its prepare */
};

struct api_column {
    struct api_pieces name;
    uint32_t tags, element_tags; /* the plan's type of the column and of a list's items, PLAN_TYPE_ANY_TAGS for any */
};

/* A container the reader is inside: where it ends in the value, the items left, and for a map or path which part
 * comes next. */
struct api_reader_frame {
    uint16_t end;
    uint16_t left;
    uint8_t tag;
    uint8_t phase;
};

enum reader_state : uint8_t { READER_START = 0, READER_RUN, READER_TOP_DONE, READER_ENDED, READER_LONG, READER_PATH };

struct api_batch;
/* A cn_lob: a string or bytes cell of its batch, read from its bytes when small, else through its locator. The batch
 * holds it alive; in_use is the flag of the batch or the reader it lives in, cleared when the handle is destroyed.
 * items: a long key or value of a long container, read through its val_items (key true for a key). */
/* A large decimal read as its text: the sign or 0., zeros, the digits before split, the point or nothing, the other
 * digits, then the exponent. Digit i counts from the most significant one. */
struct api_dec_text {
    uint64_t limbs_at, n_limbs, digits, zeros, split;
    uint32_t top_digits;
    uint8_t prefix[3], prefix_len, mid, suffix_len;
    uint8_t suffix[24];
};

struct api_value_ctx;
struct api_cell_lob {
    struct api_value_ctx *vc;
    bool *in_use;
    const uint8_t *bytes; /* small: borrowed from the batch */
    lob_loc loc;          /* large */
    uint64_t skip;        /* large: the stored bytes before the content, its length head */
    uint64_t len;
    bool large;
    const struct val_items *items;
    bool key;
    bool text; /* a large decimal: dec gives its text */
    struct api_dec_text dec;
};

/* One long container the reader is inside: its tag, for a map whether the value of its last key is still to come
 * (phase 1), and done once the reader skipped it. */
struct api_long_level {
    uint8_t tag;
    uint8_t phase;
    uint8_t done;
};

/* The text a cn_value borrows that its cell does not hold: decimal digits, blank node labels and the IRIs of RDF
 * literal datatypes. A batch's texts keep each by its cell or id in slots, so a cell read twice costs nothing more; a
 * reader's are dropped at its next call and keep no slots. */
struct api_lent;
struct api_big;
struct api_texts {
    mem_chunk chunk;
    struct api_lent **slots;
    struct api_big *big; /* allocations above MEM_CHUNK_ALLOC_MAX, each a slab of its own */
    bool open;
};

/* What value readers and lobs read through: the run whose account, pool, temp space and engine they use, the texts
 * that keep lent digits, labels and datatype IRIs, and the lock over those texts and the reader and lob flags. A batch
 * gives one, read from the host thread; a host function's call gives one on its worker, where txn is the statement's
 * transaction and every read runs in place. */
struct api_value_ctx {
    struct api_run *run;
    struct txn *txn;
    _Atomic uint32_t lock;
    struct api_texts texts;
    bool reader_open; /* the batch's own reader is taken */
};

struct api_reader {
    struct api_value_ctx *vc;
    val_ref top;
    base_cursor cur;
    const uint8_t *base; /* the bytes the short-walk frames index */
    uint32_t depth;
    uint64_t long_depth; /* open long containers: 0 for a value that is not large */
    uint8_t state;
    uint8_t item_part; /* what cn_value_reader_lob may open: 0 nothing, 1 the last map key, 2 the last value */
    uint8_t key_buf[8];
    bool lob_open;
    bool stack_open;
    struct val_items items[2]; /* long level d lives in items[d % 2]; the levels below those two in saved */
    struct api_long_level meta[2];
    val_ref key, item; /* the last key and value of the innermost long level, borrowed to its next item */
    struct run_ctx ctx;
    struct base_error error;
    struct pc_stack saved; /* the long levels below the two resident ones, each where its items stand */
    struct api_cell_lob lob;
    struct api_cell_lob path;     /* a large path being walked in READER_PATH */
    uint64_t path_off, path_left; /* the next step's offset in the path's content, and the items left */
    bool path_counted;            /* the path's count is read, at its first step */
    bool lend;                    /* the last scalar is lent, a decimal, blank node or RDF literal */
    val_ref lent;                 /* that scalar, borrowed to the next call */
    struct api_texts texts;
    /* cn_element_open: the top is a list of names and values given as a map (pairs), an inline top lives in
     * element_body, a large one is the temp large value element, dropped at close. */
    bool pairs, element_lob;
    lob_loc element;
    uint8_t element_body[FMT_INLINE_VALUE_MAX];
    struct api_reader_frame frames[API_READER_DEPTH];
    bool own;      /* a reader past the batch's first, in its own slab of the run's account */
    mem_slab slab;
    uint32_t fn_arg;               /* a host call's argument reader: its argument */
    struct api_reader *fn_next;    /* and the call's next one */
};

/* api_value.c: long level d of the reader, in its resident slot. */
struct val_items *api_reader_items(struct api_reader *reader, uint64_t level);
/* A reader readied at top: spare, a batch's own one, when vc has it free, else one in a slab of the run's account;
 * nullptr when that account has no slab left. */
struct api_reader *api_reader_claim(struct api_value_ctx *vc, struct api_reader *spare, const val_ref *top);
/* The reads of vc as tasks: on the host thread through the scheduler, on a worker in place (the turns never wait). */
[[nodiscard]] cn_status api_vc_task(const struct api_value_ctx *vc, sch_turn_fn *turn, void *state);
void api_vc_lock(struct api_value_ctx *vc);
void api_vc_unlock(struct api_value_ctx *vc);
/* A host function's argument readers, on the worker running its call. begin readies vc for the call (run is the
 * statement's run, txn its transaction); open gives the reader of argument arg over value as API_FN_READER(arg), its
 * lob as API_FN_LOB(arg), both valid until end; end closes the readers still open and frees vc's texts. */
#define API_FN_READER(arg) API_HANDLE(arg, CN_KIND_VALUE_READER, 0)
#define API_FN_LOB(arg) API_HANDLE(arg, CN_KIND_LOB, 0)
void api_fn_readers_begin(struct api_value_ctx *vc, struct api_run *run, struct txn *txn);
[[nodiscard]] cn_status api_fn_reader_open(uint32_t arg, const val_ref *value, cn_value_reader *out);
void api_fn_readers_end(void);
/* The host call's argument reader handle names, or its lob; nullptr for any other handle. */
struct api_reader *api_fn_reader(uint64_t handle);
struct api_cell_lob *api_fn_lob(uint64_t handle);
/* api_lob.c: the lob of a cell (a large path only with path), and the pieces of its content read through its batch. */
cn_status api_lob_fill(struct api_cell_lob *lob, const val_ref *cell, bool path);
cn_status api_lob_piece(struct api_cell_lob *lob, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n);

struct api_batch {
    struct api_value_ctx vc; /* its run, its texts under its lock (with the aux area) */
    struct api_batch *next; /* the run's free list or released list */
    mem_slab slab;
    mem_slab aux; /* typed column copies, taken at the first typed read */
    uint32_t aux_used;
    uint32_t aux_cols;
    struct {
        uint32_t col;
        uint32_t kind;
        uint32_t offset;
    } aux_col[API_AUX_COLS];
    uint32_t first;         /* the rows before it were read by an Arrow stream that stopped at it */
    bool resume;            /* its release gives it back to its run, which hands it out again from first */
    bool lob_open;
    struct api_cell_lob lob;
    /* A wide row's overflow values (val_ref) by column past the direct ones, decoded in one pass at its first read;
     * under lock. */
    struct api_table ov_cells;
    uint32_t ov_row;
    bool ov_ready;
    struct api_reader reader;
};

enum api_run_op : uint8_t {
    API_OP_PREPARE = 1,
    API_OP_EXECUTE,
    API_OP_NEXT,
    API_OP_CLOSE,
    API_OP_DRAIN,
    API_OP_DESTROY
};

/* The host source a statement reads now through the run's handoff slot, one at a time: the slab's bytes not yet taken,
 * asked while the host fills it. */
struct api_host_read {
    uint32_t index;
    uint32_t pos, len;
    cn_status failed; /* the host's read error, which the statement fails with */
    bool asked, ended;
};

/* A host sink being written: started once the statement took it, finished once its finish ran on the host. */
struct api_host_sink {
    struct api_run *run;
    uint32_t index;
    cn_status failed; /* the host's write or finish error, which the statement fails with */
    bool asked, finishing, commit, started, finished;
};

/* One execution, and the compile of a prepare: its account, its plan, its transaction's statement and its rows. The
 * result handle owns it; batches keep it alive until the last is released. Only the holder of busy touches it. */
struct api_run {
    struct api_runtime *runtime;
    struct api_engine *engine;
    struct api_conn *conn;
    struct api_stmt *stmt;
    struct api_graph_name gql_set;
    struct sch_owner *owner;
    mem_account account;
    uint32_t grant;
    mem_chunk chunk;
    _Atomic uint32_t busy;
    _Atomic uint32_t cancelled; /* run_ctx.cancel: nonzero is cancelled */
    bool timed_out;             /* the deadline cancelled the run */
    bool end_emitted;           /* its STMT_END event is in the ring */
    uint64_t start_ns;          /* when the run began, for its STMT_END event */
    struct base_obs obs;        /* pages read and temp bytes its turns caused */    uint64_t deadline_ns;       /* cn_execute's start plus the statement's timeout, 0 for none */
    uint64_t snapshot_deadline_ns;
    uint64_t host_poll_ns;      /* when the host's poll is next due */
    _Atomic uint32_t released_lock;
    struct api_batch *released; /* batches the host released, until a task gives their slabs back */
    bool closing;               /* under released_lock: the result's close began, so a release runs that task itself */
    struct api_batch *free_batches;
    struct api_batch *resumed; /* under released_lock: the next batch cn_result_next hands out, from its first row */
    struct api_batch *ahead;   /* under released_lock: made and not handed out yet, oldest first */
    uint32_t n_ahead, n_released; /* under released_lock: the lengths of ahead and released */
    uint32_t ahead_want;       /* batches a request may make */
    uint32_t outstanding;      /* every batch whose slab is out: the host's, ahead's and released's */
    uint32_t credit;
    uint32_t extra;            /* batches past the credit the grant grew for */
    cn_status late;            /* a failure met while making a batch ahead */
    uint64_t request_ns;       /* when the request under way began */
    bool retired; /* its result closed with batches out: the account then closes itself at its last put */
    struct base_error error;
    struct plan_arena arena;
    struct exec_ctx ctx;
    struct lang_compile *compile;
    struct api_table param_types; /* struct lang_param */
    struct lang_param_types types;
    struct opt opt;
    struct exec_stmt exec;
    struct exec_spool spool;
    struct txn *txn;
    struct txn *view;  /* the read-only transaction its batches read elements at, until the run is destroyed */
    uint64_t txn_seq;  /* the connection's transaction it ran in, 0 for its own */
    struct cn_commit_info commit;
    plan_ref logical, physical;
    struct api_table params; /* struct api_param */
    struct api_table cols;   /* struct api_column */
    struct sch_handoff handoff; /* holds a slab only while a parameter is a host source */
    struct api_host_read host;
    struct api_host_sink sink[2]; /* a CSV pair writes two */
    uint8_t sink_at;              /* the sink the handoff slab is for */
    struct api_arrow_in *arrow_in; /* the Arrow stream being read, on the host thread */
    uint32_t n_params;
    uint32_t n_cols;
    mem_slab ready; /* the next batch to hand out */
    mem_slab held[API_HELD_MAX];
    uint32_t n_held, held_at;
    cn_summary summary;
    uint64_t phase_start_ns;
    uint64_t graph, fresh_pos;
    uint8_t op;
    uint8_t phase;
    bool arena_open, compile_open, opt_open, exec_open, stmt_begun, spool_open, spooled;
    bool own_txn, read_only, streaming, finished, retry_writes, txn_unknown;
    bool plan_read_only; /* the plan writes nothing */
    bool fresh_checked;  /* this execution read the kept plan's counts again */
    bool profiled;       /* PROFILE: the first run ended, and this run returns its rows */
    bool commit_waiting; /* a commit point's commit returned CN_WAIT: it is called again for its outcome */
    struct val_ctx vals;
};

/* Statement text read piece by piece: fills dst with n bytes from offset of the text. */
typedef cn_status api_text_fill_fn(void *ctx, uint64_t offset, uint8_t *dst, uint32_t n);
/* A text in the caller's memory, read by api_text_copy. */
struct api_text {
    const char *bytes;
};
cn_status api_text_copy(void *ctx, uint64_t offset, uint8_t *dst, uint32_t n);
/* The statement of len bytes that fill reads, compiled for conn: checked against the connection's open transaction
 * and its read-only proof kept. *out is the statement object, which the caller frees with api_stmt_destroy or gives
 * to a handle of conn_slot. */
[[nodiscard]] cn_status api_stmt_compile(struct api_runtime *runtime, struct api_conn *conn, uint32_t conn_slot,
                                         uint32_t lang, uint32_t flags, uint64_t len, api_text_fill_fn *fill,
                                         void *fill_ctx, struct tmp_stream *tail, struct api_stmt **out,
                                         struct base_error *error);
void api_text_drop(struct api_engine *engine, struct tmp_stream *tail);

/* Test hook: how many executions of the statement compiled their plan, the others having reused the kept one. */
cn_status api_stmt_compiles(cn_stmt handle, uint64_t *out);
/* Test hook: whether the plan the statement last compiled holds an operator of kind op. */
cn_status api_stmt_plan_has(cn_stmt handle, uint16_t op, bool *out);
/* Test hook: the temp extents in use by the database's temp space. */
cn_status api_stmt_temp_extents(cn_stmt handle, uint64_t *out);

/* api_value_w.c: the temp large values of writers given back at destroy or at the rebind of their parameter, and the
 * statement's run defaults. */
void api_writer_stmt_destroy(struct api_runtime *runtime, struct api_stmt *stmt);
void api_lobs_rebind(struct api_runtime *runtime, struct api_stmt *stmt, uint32_t param);
uint32_t api_stmt_credit(const struct api_stmt *stmt);
uint32_t api_stmt_tickets(const struct api_stmt *stmt);
/* The temp large value a parameter's encoding names, as the statement's own loc: a run's table keeps it out of its
 * counts. */
cn_status api_lob_foreign(const struct api_stmt *stmt, struct exec_lobs *lobs, const struct fmt_lob *lob);
cn_status api_writer_decode(const struct run_ctx *ctx, base_cursor *cur, val_ref *out);
/* Test hook: the content of a string or bytes parameter from off, its length and the bytes copied. */
cn_status api_stmt_param_read(cn_stmt handle, const char *name, uint64_t name_len, uint64_t off, uint8_t *dst,
                              uint32_t cap, uint32_t *n, uint64_t *len);

/* An Arrow stream stopped at row of batch; the batch's release gives it back to its run, and the next
 * cn_result_next of the result hands it out again from that row. */
void api_batch_resume(cn_batch handle, uint32_t row);

/* api_arrow_in.c, on the host thread. A stream bound with cn_bind_arrow_source to parameter param of run, read into
 * the arrow_c byte form (io_arrow.h) a slab at a time; *n 0 at its end, after which the stream is released. */
[[nodiscard]] cn_status api_arrow_in_read(struct api_run *run, uint32_t param, uint8_t *dst, uint32_t cap,
                                          uint32_t *n);
/* Releases the streams, arrays and memory the run still holds. */
void api_arrow_in_close(struct api_run *run);

/* api_value.c: the cell of a batch as val reads it, and the batch's short lock (its aux area and reader and lob slots).
 * A cell of a wide row's overflow column is read on a worker, its bytes kept in the batch's texts; locked says the
 * caller holds the batch lock. */
cn_status batch_cell(struct api_batch *batch, uint32_t col, uint32_t row, bool locked, val_ref *out);
void batch_lock(struct api_batch *batch);
void batch_unlock(struct api_batch *batch);

/* api_value_w.c: the result writer of a host function's call, on the worker. open makes it the writer API_FN_WRITER
 * names on this thread until leave; take gives the staged encoding once the whole value is written (CN_ERR_MISUSE
 * before), a temp large value's head among them, which the caller then owns; close frees the rest. */
#define API_FN_WRITER API_HANDLE(0, CN_KIND_VALUE_WRITER, 0)
struct api_writer;
[[nodiscard]] cn_status api_fn_writer_open(const struct run_ctx *ctx, struct api_writer **out);
void api_fn_writer_leave(void);
[[nodiscard]] cn_status api_fn_writer_take(struct api_writer *w, struct api_run *run, const uint8_t **bytes, uint32_t *len);
void api_fn_writer_close(struct api_writer *w);

/* api_stmt.c: the statement's runtime and memory account, for host-thread work on its behalf. */
[[nodiscard]] cn_status api_stmt_account(cn_stmt handle, mem_runtime **runtime, mem_account *account);
static inline int api_hex_digit(uint8_t c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* api_json.c: cn_bind_text's CN_TYPE_JSON, a JSON list or map bound to the parameter by name or index; CN_ERR_ARGUMENT
 * for text that is not one JSON array or object, or an object with a repeated key. */
[[nodiscard]] cn_status api_bind_json(cn_stmt handle, const char *name, uint64_t name_len, uint32_t index,
                                      const uint8_t *text, uint64_t len);

/* api_value.c */
void api_value_from_val(const val_ref *value, cn_value *out);
/* The CN_TYPE_* of a column whose cells carry these FMT tag bits, null aside; CN_TYPE_ANY unless they make one type. */
uint32_t api_value_column_type(uint32_t tags);
/* api_value_text.c: fills what api_value_from_val leaves to a lender, a decimal's digits, a blank node's label and an
 * RDF literal's datatype IRI, read at the latest committed state of graph 0's dictionary (in a host call, through its
 * statement's transaction). The digits and label live in texts, the IRI in vc's texts; the caller holds vc's lock when
 * texts are vc's, and never when they are a reader's. CN_ERR_RESULT_CREDIT when the result's memory cannot grow,
 * CN_ERR_TYPE_UNREPRESENTABLE for a datatype IRI longer than datatype_len holds. */
[[nodiscard]] cn_status api_value_lend(struct api_value_ctx *vc, struct api_texts *texts, const val_ref *value,
                                       cn_value *out);
/* Gives back the memory of texts; with drop false it keeps its first slab for reuse, as a reader does between calls. */
void api_texts_free(struct api_texts *texts, bool drop);
/* A copy of len bytes in texts, which live as long as they do; the caller holds the lock texts need. */
[[nodiscard]] cn_status api_texts_copy(struct api_run *run, struct api_texts *texts, const uint8_t *bytes, uint32_t len,
                                       const uint8_t **out);
/* A zeroed table of n records of size bytes in texts. */
[[nodiscard]] cn_status api_texts_table(struct api_run *run, struct api_texts *texts, uint32_t n, uint32_t size,
                                        struct api_table *out);
/* Whether value is one api_value_lend fills. */
bool api_value_lent(const val_ref *value);
/* The value encoding of a scalar cn_value a bind takes: what api_value_to_val takes, and decimals, vectors and blank
 * nodes. CN_ERR_ARGUMENT for a value no bind takes (flags, a decimal digit string with a leading zero or a non-digit);
 * CN_ERR_UNSUPPORTED for an RDF literal and a vector past an inline value. */
[[nodiscard]] cn_status api_value_encode(const cn_value *value, struct val_sink *sink);
/* An RDF literal a bind or a writer takes: check gives where its datatype id goes in its encoding and the datatype IRI
 * it names (the host's, else rdf:langString with a language and xsd:string without), CN_ERR_ARGUMENT for a null pointer
 * with a length, both a datatype and a language, flags or a nonzero pad; encode writes it with datatype id 0. */
[[nodiscard]] cn_status api_literal_check(const cn_value *value, uint64_t *id_at, cn_slice *datatype);
[[nodiscard]] cn_status api_literal_encode(const cn_value *value, struct val_sink *sink);
/* api_value_w.c: the datatype ids of param's RDF literals written into the run's copy of its value, param being the
 * run's own; CN_WAIT while an IRI is interned, called again to go on. */
[[nodiscard]] cn_status api_literals_apply(struct api_run *run, struct api_param *param);
/* The pads of a decimal or RDF term are zero, as cn_batch_value leaves them. */
bool api_value_pads_zero(const cn_value *value);
/* A decimal, blank node or RDF literal cn_value as text, in the forms val_text gives. */
[[nodiscard]] cn_status api_term_text(const cn_value *value, bool json, struct val_sink *sink);
/* The val_ref of a scalar cn_value, its fixed body built in out->u.raw; CN_ERR_ARGUMENT for a value no bind takes. */
[[nodiscard]] cn_status api_value_to_val(const cn_value *value, val_ref *out);

#endif
