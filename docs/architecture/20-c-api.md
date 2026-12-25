# C API

## Responsibilities

- Be the only public surface of the engine: one header, `constellation.h`, plus `constellation_arrow.h` for trusted callers.
- Provide handles with clear lifetimes, per-call errors, streaming results, cancellation, transactions with commit tokens, host-controlled file access, and registration of host functions, aggregates and procedures.
- Stay small and stable: handle values, fixed-width integers, size-tagged option structs, and no global state visible to the caller.

## ABI rules

- The public headers are plain C11 and also compile as C++17: `uint32_t`, `uint64_t`, `int64_t`, `double`, pointers and structs of those. There are no `enum` types (constants are `#define`d `uint32_t` values), no fixed-underlying-type enums, no bit-fields, no `FILE *` and no `va_list`.
- Every option struct starts with `uint32_t struct_size`. A caller built against an older header passes a smaller size and gets defaults for the rest.
- Every function returns `cn_status` (a `uint32_t`). Output parameters are zeroed first and remain zeroed on failure.
- Only `cn_*` symbols are exported, through an export list on Windows and hidden default visibility elsewhere. The library is built both static and shared, and it imports no C++ runtime.
- No exception, `longjmp` or signal crosses the boundary. The engine installs no signal handler.
- Input strings are UTF-8 with explicit lengths. Output strings are borrowed and stay valid as documented per function. No `const char *` input exists without a length: `cn_open_options.temp_dir` has `temp_dir_len`, and every bind call, template, grant and element key takes `(name, name_len)`.
- Every public struct the engine fills starts with `uint32_t struct_size`, set by the caller. The engine zeroes the struct up to `struct_size` and fills the fields that fit. Public structs hold no `bool`: flags are `uint8_t`, 0 or 1. `cn_db_health`, `cn_memory_stats` and `cn_progress` are struct tags without a typedef, because C puts typedefs and functions in one name space. A `struct_size` larger than the library knows is accepted when the unknown tail is zero. Otherwise it is `CN_ERR_MISUSE` naming the first nonzero field.
- `cn_abi_version()` returns `major << 16 | minor`. While the major is 0, nothing is promised between builds. From major 1, functions and struct prefixes are never removed or changed within a major version.

## Handles

A handle is a 64-bit value, not a pointer: `typedef struct { uint64_t v; } cn_db;` and likewise `cn_conn`, `cn_stmt`, `cn_result`, `cn_batch`, `cn_lob`, `cn_value_reader`, `cn_value_writer`, `cn_stmt_builder`. The value packs a slot index (20 bits), a kind (4 bits) and the slot's generation (40 bits). Each slot is one 64-bit atomic word holding its generation (40 bits), a reference count (23 bits) and a closing bit, next to the object pointer. A lookup loads the word, compares kind and generation, and takes a reference with one compare-and-swap that fails when the generation moved or the closing bit is set, so a call never holds an object whose slot was reused. A handle that was closed, including one whose slot has since been given to another object, fails that comparison and the call returns `CN_ERR_HANDLE_CLOSED`. Free slots are reused oldest-freed-first, which spreads generations over the table. A slot whose generation would pass 2^40 is retired. When the last database closes, the highest generation the table issued is kept in one static process-wide word; every slot of the next runtime's table starts above it, so a stale handle kept across a runtime restart never matches a slot of a later table. If that word would pass 2^40, `cn_open` returns `CN_ERR_ID_SPACE`, which no retry clears. Zero is never a valid handle.

| Handle | Parent | Created by | Thread rule |
|---|---|---|---|
| `cn_db` | runtime | `cn_open` | Any thread |
| `cn_conn` | `cn_db` | `cn_connect` | One call at a time; another thread may call `cn_cancel` |
| `cn_stmt` | `cn_conn` | `cn_prepare`, `cn_prepare_end` | With its connection |
| `cn_result` | `cn_stmt` | `cn_execute`; one open result per statement: `cn_execute` while one is open is `CN_ERR_MISUSE` | With its connection |
| `cn_batch` | `cn_result` | `cn_result_next` | Any one thread at a time; may outlive the result |
| `cn_lob`, `cn_value_reader`, `cn_value_writer` | `cn_batch` or `cn_stmt` | 11-values-api.md | With its parent |

- A child holds a reference to its parent, so the memory of a parent is never freed under a live child.
- Every call takes a reference on its handle for its duration. `xxx_close` is idempotent and safe while another thread is inside a call on the same handle: it sets the closing bit, cancels that handle's work, and drops the caller's reference; the object is freed by whoever drops the last reference. Closing a `cn_db` cancels and closes its descendant handles. Other opens of the same database keep their own handles. Calls already in progress retain their references until they return. The last release may happen on any host thread, so bindings release the GIL and hold no monitor around every release (21-bindings.md, shared rule 3). `cn_db_open_handles(db, counts, cap)` reports what is still open, indexed by `CN_KIND_*`; entries past `CN_KINDS` are zero.
- `cn_check`, `cn_grammar_export` and `cn_template_list` are an internal statement of the connection, and the result it returns owns the statement and closes it with the result. The handle table treats the statement as the result's parent. `cn_check` at `CN_CHECK_PAGES` checks checksums, page structure, tree bounds and the space map. At `CN_CHECK_FULL`, in addition, it checks the model invariants 1 to 6 and 8 of 06-model.md and the postings of the full-text indexes, invariant 7 of 18-search.md. A report row is `(severity, kind, page, keyspace, detail)`. The page level freezes the statement's view for walking, so it reads only pages that have not been changed by a maintenance step. The allocation comparison is only reported if there was no commit, maintenance step, checkpoint or held free in the pass. Otherwise, there is one information row saying that it was skipped. The procedure behind this is `algo.check(null, null, null, {level, errors_only})`, which leaves this row out if `errors_only` is 1, so that every row it returns is a problem.
- `cn_error` is caller memory: a 792-byte, 8-aligned struct the caller declares, or null when no detail is wanted. The engine never casts a `cn_error`: it keeps a `struct base_error` in the connection or statement and copies it into the caller's object with `memcpy` when a call returns; accessors copy fields out the same way.
- Fork: every entry point compares the stored process id and returns `CN_ERR_FORKED` in a child. The id is stored from before the runtime starts until after it ends, and `cn_open` compares it before it takes the open lock, so it never waits for a thread that only the parent has. A child forked while no runtime existed opens its own databases; the open lock carries the id of its process, so one that a fork copied while held counts as free.

## Interface

```c
/* Constellation: embedded graph database. Public C interface; compiles as C11 and as C++17. */
#ifndef CONSTELLATION_H
#define CONSTELLATION_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _WIN32
#if defined(CN_SHARED) && !defined(CN_BUILDING)
#define CN_API __declspec(dllimport)
#else
#define CN_API
#endif
#else
#define CN_API __attribute__((visibility("default")))
#endif

typedef uint32_t cn_status;

/* Not errors */
#define CN_OK  0u
#define CN_EOF 1u

/* 1xx open and file */
#define CN_ERR_LOCKED             101u
#define CN_ERR_ALREADY_OPEN       102u
#define CN_ERR_RUNTIME_MISMATCH   103u
#define CN_ERR_NOT_LOCAL          104u
#define CN_ERR_FS_UNVERIFIED      105u
#define CN_ERR_SECTOR_SIZE        106u
#define CN_ERR_FORMAT_VERSION     108u
#define CN_ERR_FORMAT_FEATURE     109u
#define CN_ERR_CORRUPT_ROOT       110u
#define CN_ERR_CORRUPT_LOG        111u
#define CN_ERR_CORRUPT_PAGE       112u
#define CN_ERR_CORRUPT_TRUNCATED  113u
#define CN_ERR_RECOVERY_REQUIRED  114u
#define CN_ERR_LIMIT_TOO_SMALL    115u
#define CN_ERR_OS_COMMIT          116u
#define CN_ERR_NO_ENTROPY         117u
#define CN_ERR_IO                 118u
#define CN_ERR_FILE_EXISTS        119u
/* 2xx resources */
#define CN_ERR_MEMORY_LIMIT  201u
#define CN_ERR_TEMP_FULL     202u
#define CN_ERR_CORRUPT_TEMP  203u
#define CN_ERR_DISK_FULL     204u
#define CN_ERR_BUSY          205u /* only where a retry can succeed */
#define CN_ERR_RESULT_CREDIT 206u
#define CN_ERR_CATALOG_FULL  207u
#define CN_ERR_ID_SPACE      208u
/* 3xx transactions */
#define CN_ERR_CONFLICT         301u
#define CN_ERR_SERIALIZATION    302u
#define CN_ERR_TXN_ABORTED      303u
#define CN_ERR_SNAPSHOT_EXPIRED 304u
#define CN_COMMIT_UNKNOWN       305u
#define CN_ERR_IO_HALTED        306u
#define CN_ERR_FOREIGN_TOKEN    307u
/* 4xx statements */
#define CN_ERR_SYNTAX             401u
#define CN_ERR_SEMANTIC           402u
#define CN_ERR_TYPE               403u
#define CN_ERR_ARGUMENT           404u
#define CN_ERR_CONSTRAINT         405u
#define CN_ERR_ENTITY_NOT_FOUND   406u
#define CN_ERR_UNSUPPORTED        407u
#define CN_ERR_UNKNOWN_ZONE       408u
#define CN_ERR_INDEX_VERSION      409u
#define CN_ERR_JOB_VERSION        410u
#define CN_ERR_CANCELLED          411u
#define CN_ERR_FILE_ACCESS_DENIED 412u
/* 5xx API use */
#define CN_ERR_HANDLE_CLOSED        501u
#define CN_ERR_MISUSE               502u
#define CN_ERR_FORKED               503u
#define CN_ERR_BUSY_CONNECTION      504u
#define CN_ERR_ARROW_SCHEMA         505u
#define CN_ERR_TYPE_UNREPRESENTABLE 506u
#define CN_ERR_NOT_ALLOWED          507u
/* 6xx import and export */
#define CN_ERR_IMPORT_CORRUPT    601u
#define CN_ERR_IMPORT_LIMIT      602u
#define CN_ERR_EXPORT_LOSSY      603u
#define CN_ERR_UNSUPPORTED_RDF12 604u
/* 9xx internal: never expected; the detail is a location code */
#define CN_ERR_INTERNAL 901u

#define CN_PHASE_COMPILE 1u
#define CN_PHASE_RUNTIME 2u
#define CN_PHASE_COMMIT  3u
#define CN_PHASE_OPEN    4u

#define CN_DIAG_SYNTAX       1u
#define CN_DIAG_UNKNOWN_NAME 2u
#define CN_DIAG_TYPE         3u
#define CN_DIAG_ARGUMENTS    4u
#define CN_DIAG_UNSUPPORTED  5u
#define CN_DIAG_NOT_ALLOWED  6u
#define CN_DIAG_OTHER        7u

#define CN_DETAIL_NOT_REGULAR 1u /* with CN_ERR_FILE_ACCESS_DENIED */

/* Handles: 64-bit values, never pointers; zero is never valid. */
typedef struct cn_db { uint64_t v; } cn_db;
typedef struct cn_conn { uint64_t v; } cn_conn;
typedef struct cn_stmt { uint64_t v; } cn_stmt;
typedef struct cn_stmt_builder { uint64_t v; } cn_stmt_builder;
typedef struct cn_result { uint64_t v; } cn_result;
typedef struct cn_batch { uint64_t v; } cn_batch;
typedef struct cn_lob { uint64_t v; } cn_lob;
typedef struct cn_value_reader { uint64_t v; } cn_value_reader;
typedef struct cn_value_writer { uint64_t v; } cn_value_writer;

#define CN_KIND_DB           1u
#define CN_KIND_CONN         2u
#define CN_KIND_STMT         3u
#define CN_KIND_STMT_BUILDER 4u
#define CN_KIND_RESULT       5u
#define CN_KIND_BATCH        6u
#define CN_KIND_LOB          7u
#define CN_KIND_VALUE_READER 8u
#define CN_KIND_VALUE_WRITER 9u
#define CN_KINDS             10u

/* Version and errors */
CN_API uint32_t cn_abi_version(void); /* major << 16 | minor */
CN_API const char *cn_version_string(void);

typedef struct cn_error { uint64_t opaque[99]; } cn_error; /* 792 bytes of caller memory */
CN_API uint32_t cn_error_code(const cn_error *);
CN_API uint32_t cn_error_detail(const cn_error *);
CN_API uint32_t cn_error_phase(const cn_error *);
CN_API uint64_t cn_error_position(const cn_error *); /* statement byte offset; log block of a refused open; else UINT64_MAX */
CN_API int64_t cn_error_os(const cn_error *);
CN_API const char *cn_error_message(const cn_error *); /* NUL-terminated UTF-8 inside the cn_error */
CN_API const char *cn_error_language_code(const cn_error *); /* TCK detail, GQLSTATUS or "" */
CN_API uint32_t cn_error_retryable(const cn_error *); /* 1 for CN_ERR_CONFLICT, CN_ERR_SERIALIZATION and CN_ERR_BUSY */
CN_API cn_status cn_error_token(const cn_error *, uint8_t token[32]); /* after CN_COMMIT_UNKNOWN */
CN_API uint32_t cn_error_kind(const cn_error *); /* CN_DIAG_* or 0 */
CN_API cn_status cn_error_name(const cn_error *, char *buf, uint32_t cap, uint32_t *n); /* at most 64 bytes */
CN_API cn_status cn_error_suggestion(const cn_error *, uint32_t index, char *buf, uint32_t cap, uint32_t *n); /* CN_EOF past the last */

/* Database */
#define CN_OPEN_READ_ONLY            0x01u
#define CN_OPEN_CREATE               0x02u
#define CN_OPEN_MUST_EXIST           0x04u
#define CN_OPEN_REQUIRE_SERIALIZABLE 0x08u
#define CN_OPEN_ALLOW_UNVERIFIED_FS  0x10u /* create on a file system other than NTFS or ReFS on Windows */
#define CN_OPEN_ACCEPT_LOG_LOSS      0x20u /* read-write; only with accept_log_loss_block */
#define CN_OPEN_IMAGE_ONLY           0x40u /* read-only: the checkpointed image, no replay */
#define CN_OPEN_COMMIT_ARENA         0x80u /* the first open commits all engine memory, so no later commit can fail */

#define CN_LIMIT_ENGINE  0u
#define CN_LIMIT_PROCESS 1u /* only with an OS cap at or below memory_limit already in place */

#define CN_FS_NONE         0u
#define CN_FS_GRANTED_ONLY 1u
#define CN_FS_ALL          2u
#define CN_FS_READ  1u
#define CN_FS_WRITE 2u

#define CN_DURABLE 0u
#define CN_NO_SYNC 1u /* tests only */

typedef struct cn_open_options {
    uint32_t struct_size;
    uint32_t flags;                 /* CN_OPEN_* */
    uint64_t memory_limit;          /* 0 = 1/4 of physical RAM, at least the minimum */
    uint32_t threads;               /* 0 = physical cores; at most 64 */
    uint32_t limit_scope;           /* CN_LIMIT_* */
    const char *temp_dir;           /* null = automatic temp directory */
    uint64_t temp_dir_len;
    uint64_t temp_max_bytes;        /* 0 = the disk */
    uint64_t max_file_bytes;        /* 0 = no limit */
    uint64_t log_bytes;             /* creation only; 0 = 8 MiB */
    uint64_t accept_log_loss_block; /* the block a refused open reported */
    uint32_t page_size;             /* creation only; 0 or 4096 */
    uint32_t file_access;           /* CN_FS_NONE, CN_FS_GRANTED_ONLY, CN_FS_ALL */
    uint32_t busy_timeout_ms;       /* 0 = 30,000; UINT32_MAX = no limit */
    uint32_t max_snapshot_age_ms;   /* 0 = never */
    uint32_t max_txn_age_ms;        /* 0 = never */
    uint32_t durability;            /* CN_DURABLE, CN_NO_SYNC */
} cn_open_options;

/* path null, empty or ":memory:": a new private in-memory database. */
CN_API cn_status cn_open(const char *path, uint64_t path_len, const cn_open_options *, cn_db *out, cn_error *);
CN_API cn_status cn_close(cn_db);

typedef struct cn_recovery_info {
    uint32_t struct_size;
    uint32_t slot_used;
    uint64_t batches, txns, tail_blocks, unreadable_blocks, dropped_from_block, corruption_page;
    uint8_t slots_repaired, repair_pending, lost_acknowledged, log_ignored;
    uint8_t pad[4];
} cn_recovery_info;
CN_API cn_status cn_db_recovery_info(cn_db, cn_recovery_info *out);

#define CN_HEALTH_CHECK_NONE     0u
#define CN_HEALTH_CHECK_RUNNING  1u
#define CN_HEALTH_CHECK_CLEAN    2u
#define CN_HEALTH_CHECK_PROBLEMS 3u
struct cn_db_health {
    uint32_t struct_size;
    cn_status halted;          /* CN_OK, or the status that halted writes */
    uint32_t check_state;      /* CN_HEALTH_CHECK_* of the background check */
    uint32_t pad;
    uint64_t check_problems;
    uint64_t corruption_page;  /* 0 = none recorded */
};
CN_API cn_status cn_db_health(cn_db, struct cn_db_health *out);

CN_API cn_status cn_db_open_handles(cn_db, uint32_t *counts, uint32_t cap); /* indexed by CN_KIND_* */

struct cn_memory_stats {
    uint32_t struct_size;
    uint32_t scope;            /* CN_LIMIT_* in force */
    uint64_t limit, arena_bytes, arena_committed, engine_peak, image_bytes, stack_bytes;
    uint64_t cache_bytes, result_bytes, statement_bytes, reserve_bytes;
    uint64_t commit_failures, admissions_waiting;
    uint64_t process_private_bytes, process_peak_bytes;
    uint64_t temp_bytes, temp_max_bytes;
    uint64_t oldest_view_age_ms, oldest_view_held_bytes, oldest_txn_age_ms, durable_pins;
    uint32_t creation_unverified;
};
/* oldest_view_*: the oldest view a read-only transaction holds, since a transaction first took it, and the bytes freed
 * since then that it keeps allocated; oldest_txn_age_ms: the oldest read-write transaction; 0 when there is none. */
CN_API cn_status cn_memory_stats(cn_db, struct cn_memory_stats *out);

CN_API cn_status cn_fs_grant(cn_db, const char *dir, uint64_t len, uint32_t rights, cn_error *); /* CN_FS_READ | CN_FS_WRITE */
CN_API cn_status cn_fs_revoke_all(cn_db);

#define CN_OUTCOME_COMMITTED     1u
#define CN_OUTCOME_NOT_COMMITTED 2u
#define CN_OUTCOME_IN_PROGRESS   3u
#define CN_OUTCOME_EXPIRED       4u
CN_API cn_status cn_commit_outcome(cn_db, const uint8_t token[32], uint32_t *outcome, uint64_t *csn, cn_error *);

/* Observation events */
#define CN_EVENT_STMT_END   1u
#define CN_EVENT_GRANT_WAIT 2u
#define CN_EVENT_SPILL      3u
#define CN_EVENT_COMMIT     4u
#define CN_EVENT_CHECKPOINT 5u
typedef struct cn_event {
    uint8_t version, kind;
    uint16_t outcome;
    uint32_t source;
    uint64_t exec_id, time_ns, counters[5];
} cn_event; /* 64 bytes; never statement text, values or paths */
CN_API cn_status cn_events_read(cn_db, cn_event *out, uint32_t cap, uint32_t *n, uint64_t *lost); /* any thread; never blocks */

/* Templates */
CN_API cn_status cn_template_add(cn_db, const char *name, uint64_t name_len, uint32_t lang, const char *text, uint64_t len,
                                 cn_error *); /* read-only statements; a used name is CN_ERR_ARGUMENT */
/* The same template in pieces: begin, append each piece in order, end. */
CN_API cn_status cn_template_add_begin(cn_db, const char *name, uint64_t name_len, uint32_t lang, cn_stmt_builder *out, cn_error *);
CN_API cn_status cn_template_add_append(cn_stmt_builder, const char *text, uint64_t len, cn_error *);
CN_API cn_status cn_template_add_end(cn_stmt_builder, cn_error *);

/* Connections */
#define CN_CONN_READ_ONLY      1u
#define CN_CONN_TEMPLATES_ONLY 2u /* implies CN_CONN_READ_ONLY */
typedef uint32_t (*cn_poll_fn)(void *ctx);

CN_API cn_status cn_connect(cn_db, cn_conn *out, cn_error *);
CN_API cn_status cn_disconnect(cn_conn);
CN_API cn_status cn_cancel(cn_conn); /* any thread; never blocks; the call running now only */
CN_API cn_status cn_conn_set_interrupt(cn_conn, uint32_t period_ms, cn_poll_fn poll, void *ctx); /* host thread; nonzero cancels */
CN_API cn_status cn_conn_restrict(cn_conn, uint32_t mode); /* accumulates; never lifted */

#define CN_PROGRESS_IDLE         0u
#define CN_PROGRESS_COMPILING    1u
#define CN_PROGRESS_RUNNING      2u
#define CN_PROGRESS_WAITING_HOST 3u
#define CN_PROGRESS_COMMITTING   4u
struct cn_progress {
    uint32_t struct_size;
    uint32_t state;            /* CN_PROGRESS_* */
    uint64_t rows, pages_read, temp_bytes_written, elapsed_us;
    uint64_t units_done, units_total; /* loads and algorithms; 0 when unknown */
    uint8_t cancel_pending;
    uint8_t pad[7];
};
CN_API cn_status cn_progress(cn_conn, struct cn_progress *out); /* any thread */

/* Statements */
#define CN_LANG_OPENCYPHER 1u
#define CN_LANG_GQL        2u
#define CN_LANG_GREMLIN    4u
#define CN_LANG_SPARQL     5u
#define CN_LANG_GRAPHQL    6u
#define CN_EXPLAIN 1u
#define CN_PROFILE 2u

CN_API cn_status cn_prepare(cn_conn, uint32_t lang, const char *text, uint64_t len, uint32_t flags, cn_stmt *out, cn_error *);
CN_API cn_status cn_prepare_begin(cn_conn, uint32_t lang, uint32_t flags, cn_stmt_builder *out, cn_error *);
CN_API cn_status cn_prepare_append(cn_stmt_builder, const char *text, uint64_t len, cn_error *);
CN_API cn_status cn_prepare_end(cn_stmt_builder, cn_stmt *out, cn_error *); /* frees the builder in every case */
CN_API cn_status cn_stmt_builder_abort(cn_stmt_builder); /* frees a builder that is not ended; idempotent */
CN_API cn_status cn_template_prepare(cn_conn, const char *name, uint64_t name_len, cn_stmt *out, cn_error *);
CN_API cn_status cn_stmt_param_count(cn_stmt, uint32_t *n);
CN_API cn_status cn_stmt_param_name(cn_stmt, uint32_t index, uint64_t offset, char *buf, uint32_t cap, uint32_t *n, uint64_t *len);
CN_API cn_status cn_stmt_close(cn_stmt);

#define CN_STMT_RESULT_CREDIT_BYTES 1u /* one batch (65,536) to CN_CREDIT_BATCHES_MAX batches */
#define CN_STMT_PRIORITY            2u
#define CN_STMT_TIMEOUT_MS          3u
#define CN_STMT_EXPLAIN_GRANT_BYTES 4u
#define CN_CREDIT_BATCHES_MAX       16u
CN_API cn_status cn_stmt_set_u64(cn_stmt, uint32_t option, uint64_t value);
/* The operation the next executions of a GraphQL document with several run; empty: none. The text is copied. The
 * statement's parameters are the variables of all its operations. */
#define CN_STMT_GRAPHQL_OPERATION 1u
CN_API cn_status cn_stmt_set_text(cn_stmt, uint32_t option, const char *text, uint64_t len, cn_error *);

/* Values */
#define CN_TYPE_ANY            0u /* declared column type only */
#define CN_TYPE_NULL           1u
#define CN_TYPE_BOOL           2u
#define CN_TYPE_INT64          3u
#define CN_TYPE_FLOAT64        4u
#define CN_TYPE_DECIMAL        5u
#define CN_TYPE_STRING         6u
#define CN_TYPE_BYTES          7u
#define CN_TYPE_DATE           8u
#define CN_TYPE_LOCAL_TIME     9u
#define CN_TYPE_TIME           10u
#define CN_TYPE_LOCAL_DATETIME 11u
#define CN_TYPE_DATETIME       12u
#define CN_TYPE_DURATION       13u
#define CN_TYPE_UUID           14u
#define CN_TYPE_VECTOR         15u
#define CN_TYPE_NODE           16u
#define CN_TYPE_RELATIONSHIP   17u
#define CN_TYPE_PATH           18u
#define CN_TYPE_LIST           19u
#define CN_TYPE_SET            20u
#define CN_TYPE_MAP            21u
#define CN_TYPE_RDF_TERM       22u
#define CN_TYPE_RDF_TRIPLE     23u
#define CN_TYPE_UNBOUND        24u
#define CN_TYPE_JSON           25u /* cn_bind_text only: a JSON list or map */
#define CN_TYPE_PROPERTY       26u /* u.bytes: opaque property identity lent by the batch or reader */

#define CN_VALUE_LARGE 1u /* above 1,000 encoded bytes: read through cn_lob */

#define CN_RDF_IRI     1u
#define CN_RDF_BLANK   2u
#define CN_RDF_LITERAL 3u
#define CN_RDF_DIR_NONE 0u
#define CN_RDF_DIR_LTR  1u
#define CN_RDF_DIR_RTL  2u

#define CN_VEC_F16 1u
#define CN_VEC_F32 2u
#define CN_VEC_F64 3u
#define CN_VEC_I8  4u

/* Pointers are borrowed: from cn_batch_value until the batch is released; from cn_value_reader_next until the next
 * call on that reader; into cn_bind_value for the call only. */
typedef struct cn_value {
    uint32_t type;  /* CN_TYPE_* */
    uint32_t flags; /* CN_VALUE_LARGE */
    union {
        uint8_t boolean;
        int64_t i64;
        double f64;
        struct { const uint8_t *ptr; uint64_t len; } bytes;          /* string (UTF-8), bytes; LARGE: len only */
        struct { const char *digits; uint64_t digits_len; int64_t scale; uint8_t negative; uint8_t pad[7]; } decimal;
        struct { int64_t days; int64_t nanos; int32_t offset_seconds; uint32_t zone_len; const char *zone; } temporal;
        struct { int64_t months, days, seconds; int32_t nanos; uint32_t pad; } duration;
        uint8_t uuid[16];
        struct { uint32_t element; uint32_t dim; const void *data; } vector; /* CN_VEC_*, little-endian elements */
        struct { uint64_t graph, id; } node;
        struct { uint64_t graph, id, start, end; } relationship;
        struct { uint64_t count; } container;                          /* path steps, list, set, map items */
        struct {
            const uint8_t *lexical, *datatype, *lang;
            uint32_t lexical_len;
            uint16_t datatype_len, lang_len;
            uint8_t kind, direction, pad[6];
        } term;
        uint8_t raw[40];
    } u;
} cn_value; /* 48 bytes */

#define CN_TEXT_PLAIN 1u
#define CN_TEXT_JSON  2u
/* A scalar that is not LARGE, as text from byte offset; *done is 1 after the last byte. */
CN_API cn_status cn_value_text(const cn_value *, uint32_t style, uint64_t offset, char *buf, uint32_t cap, uint32_t *n,
                               uint8_t *done);

/* Parameters: copied when bound; a bind during an open result changes only the next execution. */
CN_API cn_status cn_bind_value(cn_stmt, const char *name, uint64_t name_len, const cn_value *value);
CN_API cn_status cn_bind_text(cn_stmt, const char *name, uint64_t name_len, uint32_t type, const char *text, uint64_t len,
                              cn_error *); /* parsed by the engine as that CN_TYPE_*, never guessed */

typedef uint32_t cn_value_event;
#define CN_VE_SCALAR       1u
#define CN_VE_LARGE_SCALAR 2u
#define CN_VE_LIST_BEGIN   3u
#define CN_VE_LIST_END     4u
#define CN_VE_MAP_BEGIN    5u
#define CN_VE_MAP_KEY      6u
#define CN_VE_MAP_END      7u
#define CN_VE_PATH_BEGIN   8u
#define CN_VE_PATH_NODE    9u
#define CN_VE_PATH_REL     10u
#define CN_VE_PATH_END     11u
#define CN_VE_END          12u
#define CN_VE_TRIPLE_BEGIN 13u
#define CN_VE_TRIPLE_END   14u

CN_API cn_status cn_bind_value_begin(cn_stmt, const char *name, uint64_t name_len, cn_value_writer *out);
CN_API cn_status cn_value_writer_scalar(cn_value_writer, const cn_value *value);
CN_API cn_status cn_value_writer_scalars(cn_value_writer, const cn_value *values, uint32_t n); /* each in order, up to the first refused */
CN_API cn_status cn_value_writer_bytes(cn_value_writer, const void *bytes, uint32_t n); /* continues a string, bytes or key */
CN_API cn_status cn_value_writer_begin(cn_value_writer, cn_value_event container); /* LIST_BEGIN, MAP_BEGIN, MAP_KEY */
CN_API cn_status cn_value_writer_end(cn_value_writer); /* container, key, or the whole value: then bound and closed */
CN_API cn_status cn_value_writer_close(cn_value_writer); /* discards an unfinished value */

typedef struct cn_source {
    uint32_t struct_size;
    uint32_t pad;
    cn_status (*read)(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n); /* *n = 0 at the end */
    void *ctx;
} cn_source;
typedef struct cn_sink {
    uint32_t struct_size;
    uint32_t pad;
    cn_status (*write)(void *ctx, const uint8_t *src, uint32_t n);
    cn_status (*finish)(void *ctx, uint32_t commit); /* commit 0: discard every byte received */
    void *ctx;
} cn_sink;
/* For COPY ... FROM $name and COPY ... TO $name. Callbacks run on the host thread inside cn_execute or cn_result_next of the
 * statement and must not call the API (CN_ERR_MISUSE). */
CN_API cn_status cn_bind_source(cn_stmt, const char *name, uint64_t name_len, const cn_source *);
CN_API cn_status cn_bind_sink(cn_stmt, const char *name, uint64_t name_len, const cn_sink *);

/* Results */
typedef struct cn_summary {
    uint32_t struct_size;
    uint32_t pad;
    uint64_t rows;
    uint64_t nodes_created, nodes_deleted, relationships_created, relationships_deleted;
    uint64_t properties_set, labels_added, labels_removed, triples_added, triples_removed;
    uint64_t compile_us, execute_us, commit_us;
    uint64_t csn; /* autocommit write: its commit number; else 0 */
} cn_summary;

CN_API cn_status cn_execute(cn_stmt, cn_result *out, cn_error *); /* one open result per statement */
CN_API cn_status cn_result_column_count(cn_result, uint32_t *n);
CN_API cn_status cn_result_column(cn_result, uint32_t index, uint64_t *name_len, uint32_t *declared_type);
CN_API cn_status cn_result_column_name(cn_result, uint32_t index, uint64_t offset, char *buf, uint32_t cap, uint32_t *n);
CN_API cn_status cn_result_next(cn_result, cn_batch *out, cn_error *); /* CN_EOF at the end */
CN_API cn_status cn_result_summary(cn_result, cn_summary *out);       /* after CN_EOF */
CN_API cn_status cn_result_close(cn_result);

#define CN_CHECK_PAGES 1u
#define CN_CHECK_FULL  2u
CN_API cn_status cn_check(cn_conn, uint32_t level, cn_result *report, cn_error *);         /* rows (severity, kind, page, keyspace, detail) */
CN_API cn_status cn_grammar_export(cn_conn, uint32_t lang, cn_result *out, cn_error *);    /* rows (kind, name, text) */
CN_API cn_status cn_template_list(cn_conn, cn_result *out, cn_error *);                    /* rows (name, language, text) */

/* Batches */
CN_API cn_status cn_batch_rows(cn_batch, uint32_t *n);
CN_API cn_status cn_batch_value(cn_batch, uint32_t col, uint32_t row, cn_value *out); /* containers: type and count only */
CN_API cn_status cn_batch_column_int64(cn_batch, uint32_t col, const int64_t **data, const uint8_t **valid);  /* one byte per row */
CN_API cn_status cn_batch_column_double(cn_batch, uint32_t col, const double **data, const uint8_t **valid);
CN_API cn_status cn_batch_column_bool(cn_batch, uint32_t col, const uint8_t **data, const uint8_t **valid);
CN_API cn_status cn_batch_release(cn_batch); /* any thread */

CN_API cn_status cn_lob_open(cn_batch, uint32_t col, uint32_t row, cn_lob *out, cn_error *);
CN_API cn_status cn_lob_size(cn_lob, uint64_t *bytes);
CN_API cn_status cn_lob_read(cn_lob, uint64_t offset, void *buf, uint32_t cap, uint32_t *n, cn_error *);
CN_API cn_status cn_lob_close(cn_lob);

CN_API cn_status cn_value_reader_open(cn_batch, uint32_t col, uint32_t row, cn_value_reader *out, cn_error *);
CN_API cn_status cn_value_reader_next(cn_value_reader, cn_value_event *event, cn_value *scalar, cn_error *);
CN_API cn_status cn_value_reader_skip(cn_value_reader); /* the container just begun */
CN_API cn_status cn_value_reader_lob(cn_value_reader, cn_lob *out); /* after LARGE_SCALAR or a large MAP_KEY */
CN_API cn_status cn_value_reader_close(cn_value_reader);

#define CN_PART_LABELS     1u /* node labels, or the relationship type, as a list of strings */
#define CN_PART_PROPERTIES 2u /* a map */
#define CN_PART_PROPERTY   3u /* the value of key; null when absent */
/* element: a node or relationship value taken from this batch, at any depth. */
CN_API cn_status cn_element_open(cn_batch, const cn_value *element, uint32_t part, const char *key, uint64_t key_len,
                                 cn_value_reader *out, cn_error *);

/* Transactions */
#define CN_TXN_READ_ONLY    1u
#define CN_TXN_SERIALIZABLE 2u
typedef struct cn_commit_info {
    uint32_t struct_size;
    uint32_t pad;
    uint64_t csn;
    uint8_t token[32];
    uint64_t log_bytes, queue_wait_us, sync_us;
} cn_commit_info;
CN_API cn_status cn_begin(cn_conn, uint32_t flags, cn_error *);
CN_API cn_status cn_commit(cn_conn, cn_commit_info *info, cn_error *); /* CN_OK, or CN_COMMIT_UNKNOWN with the token */
CN_API cn_status cn_rollback(cn_conn);
CN_API cn_status cn_txn_token(cn_conn, uint8_t token[32]);

/* Registration of trusted native code. Callbacks run on engine workers, must not block, keep pointers after they
 * return, use more than 16 KiB of stack, or call any function but cn_fn_* on their own context. */
typedef struct cn_fn_ctx cn_fn_ctx; /* valid during one callback */
#define CN_FN_DETERMINISTIC 1u
#define CN_AGG_COLLECTING   2u

CN_API void *cn_fn_user(cn_fn_ctx *);
CN_API cn_status cn_fn_arg_read(cn_fn_ctx *, uint32_t arg, uint64_t offset, void *buf, uint32_t cap, uint32_t *n); /* large args */
CN_API cn_status cn_fn_arg_reader(cn_fn_ctx *, uint32_t arg, cn_value_reader *out); /* containers; collecting: arg 0 is the group */
CN_API cn_status cn_fn_result_append(cn_fn_ctx *, const void *bytes, uint32_t n);     /* string or bytes result of any length */
CN_API cn_status cn_fn_result_writer(cn_fn_ctx *, cn_value_writer *out);          /* container result */
CN_API cn_status cn_fn_row(cn_fn_ctx *, const cn_value *cells, uint32_t n);       /* table function row; CN_EOF: batch full, return */
CN_API cn_status cn_fn_error(cn_fn_ctx *, cn_status code, const char *message, uint64_t len);

typedef struct cn_function_def {
    uint32_t struct_size;
    uint32_t flags;                /* CN_FN_DETERMINISTIC */
    const char *signature;         /* "ns.name(a :: INTEGER, b = 1 :: FLOAT?) :: STRING?" */
    uint64_t signature_len;
    cn_status (*call)(cn_fn_ctx *, const cn_value *args, uint32_t n, cn_value *out);
    void *user;
} cn_function_def;

typedef struct cn_aggregate_def {
    uint32_t struct_size;
    uint32_t flags;                /* CN_FN_DETERMINISTIC, CN_AGG_COLLECTING */
    const char *signature;
    uint64_t signature_len;
    uint32_t state_size;           /* fixed state: 1 to 4,096 bytes of plain data; collecting: 0 */
    uint32_t pad;
    void (*init)(void *state);
    cn_status (*step)(cn_fn_ctx *, void *state, const cn_value *args, uint32_t n);
    cn_status (*merge)(cn_fn_ctx *, void *state, const void *other);
    cn_status (*finalize)(cn_fn_ctx *, void *state, cn_value *out); /* collecting: state null */
    void *user;
} cn_aggregate_def;

typedef struct cn_table_function_def {
    uint32_t struct_size;
    uint32_t flags;
    const char *signature;         /* "ns.name(a :: INTEGER) :: (x :: STRING?, y :: INTEGER)" */
    uint64_t signature_len;
    uint32_t state_size;           /* 1 to 4,096 */
    uint32_t pad;
    cn_status (*open)(cn_fn_ctx *, void *state, const cn_value *args, uint32_t n);
    cn_status (*next)(cn_fn_ctx *, void *state, uint32_t *done); /* emits at most one batch with cn_fn_row */
    void (*close)(void *state);
    void *user;
} cn_table_function_def;

typedef struct cn_table_procedure_def {
    uint32_t struct_size;
    uint32_t pad;
    const char *signature;         /* no outputs: a VOID procedure */
    uint64_t signature_len;
    const cn_value *cells;         /* rows * (inputs + outputs), copied at registration */
    uint64_t rows;
} cn_table_procedure_def;

CN_API cn_status cn_register_function(cn_db, const cn_function_def *, cn_error *);
CN_API cn_status cn_register_aggregate(cn_db, const cn_aggregate_def *, cn_error *);
CN_API cn_status cn_register_table_function(cn_db, const cn_table_function_def *, cn_error *);
CN_API cn_status cn_register_table_procedure(cn_db, const cn_table_procedure_def *, cn_error *);

#ifdef __cplusplus
}
#endif

#endif
```

Value access, large values and parameter binding are in 11-values-api.md. Arrow: `constellation_arrow.h`, same file.

`cn_stmt_set_text(CN_STMT_GRAPHQL_OPERATION)` names the operation of a GraphQL document that the next executions run. The statement keeps a copy of the name, of any length, until another call replaces it; an empty text removes it. The name can be set before or after the binds, because the statement's parameters are the variables of all the document's operations, a name that several define counting once. `cn_prepare` accepts a document with several operations; its execute fails with `CN_ERR_SEMANTIC` when no name is set or when no operation has that name. A statement of another language, an unknown option, and a null text with a length are `CN_ERR_ARGUMENT`. The api points `lang_compile.graphql_operation` at the copy after `lang_compile_open` (13-parser-binder.md).

The change counters of `cn_summary` follow the store: each node or relationship created or deleted, each property written or removed (one that was not there does not count), each label added or removed and each triple added or removed counts once, when its store call returns `CN_OK`. `exec` points the statement's store state at the run's counters (`store_stmt_count_into`) each time it opens it, so a statement that waits or resumes counts each change once. A `COPY ... FROM` on the fast path builds its graph without those calls and adds its nodes and relationships when it emits its result row.

When a statement is compiled at its execute, the api sets `exec_ctx.param` and `param_ctx`, so a front end can read the bound values. At `cn_prepare` these are null. A prepare never fails a valid statement for lack of values: when its compile ends with no plan, the statement keeps no plan and the first execute compiles it with the bound values. A plan whose `plan_sem.value_keyed` is 1 is cached under a hash of the parameter value and type as well, so each set of values that shape the plan gets its own entry.

Host data without file paths: a statement names a host source or sink as a parameter, `COPY Person FROM $people (…)`, `COPY (MATCH …) TO $out {format: 'parquet'}`, and the host binds it with `cn_bind_source` or `cn_bind_sink` (Arrow: `cn_bind_arrow_source`, 11-values-api.md). Imports and exports therefore take the one compile, check, plan and execute path (invariant 5), restrictions apply to them like to any statement, and their counts come back in `cn_result_summary`. The callbacks run on the host thread inside `cn_execute` or `cn_result_next` of that statement, through its handoff slot; several sources of one load share the slot, each handover carrying the source's ordinal. A source's `read` returning 0 bytes ends that source; an error from any callback fails the statement and calls `finish(ctx, 0)` on every sink it opened.

`cn_bind_source` and `cn_bind_sink` copy the callbacks onto the statement's parameter of that name. The name must be non-empty and one of the statement's parameters, and a null source, sink or callback is `CN_ERR_ARGUMENT`; a closed statement is `CN_ERR_HANDLE_CLOSED`. A bind calls no callback, and a statement closed without a run calls none. A value bind on the same name is accepted afterwards. A source has no close callback. `COPY` reads its host sources one at a time in list order, each copied whole into temp before its rows are parsed, so the parse and the load read the copy; a source bound to no `COPY` item is never read. A `read` error fails the statement with that status. `COPY (query) TO` writes one sink and `COPY GRAPH ... TO` in CSV up to two (19-import-export.md); a sink bound to no target is never written.

A host that gives a connection to code it does not trust restricts it first: `CN_CONN_READ_ONLY` admits only read-only statements, `CN_CONN_TEMPLATES_ONLY` only the templates registered on the database, both with `CN_ERR_NOT_ALLOWED` otherwise (13-parser-binder.md). The restriction stays until the connection closes; modes accumulate and are never lifted. `cn_conn_restrict` on a connection whose open transaction has written is `CN_ERR_MISUSE`. A restricted connection performs no statement-initiated file access in statements it prepares itself: a path in `LOAD CSV`, `COPY` or SPARQL `LOAD` fails with `CN_ERR_NOT_ALLOWED` when the statement opens it, whatever the database's `file_access`; a template keeps the database's setting, since the host vetted its text, and bound host sources and sinks are not files and stay allowed. `CN_PROFILE` of a write is refused on a restricted connection like the write itself. Diagnostics (`cn_error_kind`, `cn_error_name`, `cn_error_suggestion`) and the grammar export serve hosts that generate statements; observation events are described in 00-overview.md.

`cn_open` runs recovery (08-log-recovery.md) and fills the database's `cn_recovery_info`. After it, a read-write open deletes the database's dead temp directories and, when `corruption_page` is set, submits the background full check: an `algo.check` job at the full level with the option `errors_only` (no information row), so it runs on a background grant at its pin while reads and writes go on. A refused submission (four pins held) leaves the record and starts nothing; the next open tries again. A read-only open starts nothing. That check reports through `cn_db_health`, which reads the job's state: `check_state` goes from `RUNNING` to `CLEAN` or `PROBLEMS`, with the job's row count as the count of problems; a job that failed or was cancelled (a close cancels it) reports `NONE`. The call that sees the job end drops it. A clean pass clears the database's corruption record (08-log-recovery.md) through `ckpt_corruption_clear`, with the record's mark taken at submission. `cn_db_health` also reports the status that halted writes, if any.

Open options:

- `CN_OPEN_COMMIT_ARENA` on the open that starts the runtime commits the whole memory arena at once. Without it, the address range of the arena is reserved and each 64 KiB slab is committed when first taken, never beyond `memory_limit` (01-memory.md). Later opens in the process ignore the flag.
- `CN_OPEN_ACCEPT_LOG_LOSS` (read-write only) takes effect only when `accept_log_loss_block` equals the block named by the open it repairs: a refused open reports that block in `cn_error_position` (phase `CN_PHASE_OPEN`), and the reads are retried before anything is dropped; another block, or none unreadable, opens normally and drops nothing. `CN_OPEN_IMAGE_ONLY` needs `CN_OPEN_READ_ONLY`. `CN_OPEN_CREATE` with `CN_OPEN_MUST_EXIST`, `ACCEPT_LOG_LOSS` with `READ_ONLY` or `IMAGE_ONLY`, and either repair flag on an in-memory database are `CN_ERR_ARGUMENT` naming the flags.
- Two paths to the same open file, including hard links, share one engine and have independently closable handles. An incompatible access mode, durability setting, file access policy, timeout, age limit, file limit or temp configuration returns `CN_ERR_ALREADY_OPEN`. A second open cannot request repair.
- `max_snapshot_age_ms` limits the age of a read-only snapshot. Zero disables expiry. The next execution in an expired read-only transaction or the next fetch of an expired streaming read returns `CN_ERR_SNAPSHOT_EXPIRED`. Close the result and end the transaction to release its snapshot. `max_txn_age_ms` limits explicit read-write transactions. Once expired they return `CN_ERR_TXN_ABORTED` on execution or fetch and roll back on a commit attempt.
- A missing file is created unless the open is read-only or requires an existing database, in which case it returns `CN_ERR_IO`. A failed open removes a file it created. A writable open, including `CN_OPEN_CREATE`, restarts an unfinished creation only on proof that the file is one: no valid root, and the creation record in a root slot (04-format.md) or a file of zeros no longer than one slot transfer. A zero-length file qualifies. Otherwise `CN_OPEN_CREATE` refuses an existing file with `CN_ERR_FILE_EXISTS`. A file without a valid root is left untouched on `CN_ERR_CORRUPT_ROOT`. A creation whose log run leaves no page under `max_file_bytes` fails with `CN_ERR_DISK_FULL` before it writes or grows the file, and no later growth of the creation passes the limit.
- A specified temp directory must exist and be writable; a non-null `temp_dir` with `temp_dir_len` 0 is `CN_ERR_ARGUMENT`. By default in-memory databases use the OS temp directory. File databases use the database directory, with the OS temp directory as a fallback for read-only opens denied access there.
- A nonzero `temp_max_bytes` must cover two 65,536-byte extents for each possible simultaneous statement. A smaller value returns `CN_ERR_ARGUMENT` with the minimum in bytes. Zero leaves the limit to the disk.
- `busy_timeout_ms` bounds the waits for slots, gates and locks: 0 means 30,000 ms and `UINT32_MAX` no limit, so a zero-initialized struct never fails at random under load. A statement waiting for its memory grant, and a prepare waiting behind that queue, return `CN_ERR_BUSY` at this bound, and at once when only the open results and statements of its own connection hold the memory (01-memory.md). With `UINT32_MAX`, a thread that runs a statement on one connection while it leaves results open on another can wait without end: read or close them first. An open that finds no memory while other databases of the process are open retries within this bound, since their statements give memory back as they end; with no other database open, `CN_ERR_MEMORY_LIMIT` returns at once. Open also retries sharing violations and access denials within that timeout, with increasing delays from 25 to 250 ms.
- `CN_LIMIT_PROCESS` from a library host succeeds only if `os_process_cap_get` reports a cap at or below `L` already in place, set by the CLI or by the host. Otherwise it is `CN_ERR_UNSUPPORTED` naming `limit_scope` (01-memory.md). A later open whose resolved `(L, N, scope)` differs from the runtime's fails with `CN_ERR_RUNTIME_MISMATCH`. Defaults are resolved before the comparison.

`cn_prepare` binds names; `cn_execute` plans for the execution's catalog version, parameter types and grant, and binds again when the catalog changed since prepare (13-parser-binder.md). A prepared statement is therefore valid across DDL. Binds are copied when made; a bind while a result is open changes only the next execution.
Without `cn_begin`, each `cn_execute` is its own transaction (autocommit): read-only if the plan proves it, else read-write, committed before the first row is released. GQL `START TRANSACTION`, `COMMIT` and `ROLLBACK` in statement text map to the same functions. A write statement on a database opened read-only is `CN_ERR_NOT_ALLOWED`. A statement that fails after its first write makes its transaction abort-only: every later statement and `cn_commit` return `CN_ERR_TXN_ABORTED`, and the transaction is rolled back (07-mvcc.md). There are no savepoints. `cn_commit` fills a `cn_commit_info` when one is passed; `cn_rollback` with no transaction open returns `CN_OK`; `cn_begin` inside a transaction is `CN_ERR_MISUSE`.

`cn_execute` takes its result's handle slot before the statement runs, so a full handle table is `CN_ERR_BUSY` with nothing run, and a write that committed never answers a retryable error. A failed commit reports the same error from `cn_commit`, from an autocommit statement and from a GQL `COMMIT`: `CN_COMMIT_UNKNOWN` when the transaction may have committed, with its token in the error (`cn_error_token`) and a message that sends the caller to `cn_commit_outcome` after a reopen; otherwise the commit rolled back. Both bindings carry the token on their exception.

A GQL program's `START TRANSACTION`, `COMMIT` and `ROLLBACK` map to the same functions: `START TRANSACTION` inside a transaction fails with GQLSTATUS 25G01, a write in a `READ ONLY` transaction with 25G03, a commit that rolled back with 40000 and a commit with an unknown outcome with 40003, and a program that fails rolls back the transaction it began. `COMMIT` or `ROLLBACK` with no transaction open ends the one its program began. `SESSION SET GRAPH` names the graph the connection's later GQL statements use, `SESSION RESET` and `SESSION CLOSE` put back the default graph, and `SESSION CLOSE` also rolls back an open transaction.

`cn_txn_token` returns the 32-byte token of the connection's open transaction: the database id, the transaction id and the transaction's nonce. It is `CN_ERR_MISUSE` with no open transaction, in a read-only transaction and before the transaction's first write, and it stays the same after every later write. `cn_commit_outcome` reads what a token names in this database, as a worker task. It gives `CN_OUTCOME_IN_PROGRESS` while the transaction is active or committing in this open database, `CN_OUTCOME_COMMITTED` with its `csn` after its commit (also after a reopen), `CN_OUTCOME_NOT_COMMITTED` after a rollback or for an id or nonce the database did not issue, and `CN_ERR_FOREIGN_TOKEN` for a token of another database.

`cn_prepare_begin` opens a statement builder on a connection, with the language and the `CN_EXPLAIN` or `CN_PROFILE` flags; any other bit and a null `out` are `CN_ERR_ARGUMENT`. `cn_prepare_append` adds text in pieces of any size and any piece lengths, and `cn_prepare_end` compiles the pieces as `cn_prepare` does and frees the builder in every case, so a second end is `CN_ERR_HANDLE_CLOSED`. The builder keeps the first 32 KiB of a prepared statement in memory and appends the remaining text to a rewindable temp stream. The statement takes ownership of that stream for recompilation. A compile error's position is its byte offset in the whole text. A builder holds its connection, or the database of a template builder, until it is ended or aborted, and `cn_stmt_builder_abort` frees an unended builder. A builder whose append failed refuses its end with `CN_ERR_MISUSE`. A connection that is restricted to templates refuses the end with `CN_ERR_NOT_ALLOWED`, whether the restriction came before the begin or after it. A statement builder and a template builder refuse each other's appends and ends with `CN_ERR_MISUSE`.

`cn_template_add` registers a read-only statement under a name for the database, and `cn_template_add_begin`, `cn_template_add_append` and `cn_template_add_end` add the same template in pieces. A name already registered is `CN_ERR_ARGUMENT`; a name of any length works. A text that does not parse is refused at the add with its syntax error, a text that writes is `CN_ERR_NOT_ALLOWED` at the add, and an unknown language is `CN_ERR_ARGUMENT` at the add. In each case the name is not registered. A text whose writes show only once its values are bound or its GraphQL operation is named is registered, and an execution that would write is `CN_ERR_NOT_ALLOWED`. `cn_template_prepare` prepares a registered name on a connection, and a name that is not registered is `CN_ERR_ARGUMENT`. Templates live until the database closes. `cn_template_list` returns one row per registered template, in the order they were added: its name, its language as the CLI names it (`opencypher`, `gql`, `gremlin`, `sparql`, `graphql`) and its text, each a string of any length; a connection restricted to templates may list them.

A decimal cell gives its sign, scale and the ASCII digits of its magnitude, the first digit not zero unless the value is zero. A blank node gives `CN_RDF_BLANK` and the label `b` followed by its id in decimal, which `cn_value_text` prints as `_:b7`. An RDF literal gives its lexical form, its language tag and direction, and its datatype IRI, read from graph 0's dictionary at the latest committed state by a snapshot of its own, since the dictionary entry is committed before any literal names it and never changes. The digits, labels and datatype IRIs `cn_batch_value` lends stay in the batch until its release, kept per cell and per datatype, so a cell read again lends the same bytes; a reader's stay until its next call. When the result's memory cannot hold them the call is `CN_ERR_RESULT_CREDIT`, and a datatype IRI longer than `datatype_len` holds (65,535 bytes) is `CN_ERR_TYPE_UNREPRESENTABLE`. `cn_value_text` prints a decimal in the form `val_text` gives, from any digits, scale and sign a host sets, and refuses a digit string that is empty, holds a non-digit or starts with a zero before other digits, as `CN_ERR_ARGUMENT`. It prints a vector of any dimension as its elements in brackets, each in `val_text`'s float64 text (an i8 element as an integer), separated by `, ` in the plain style and `,` in JSON; an unknown element kind is `CN_ERR_ARGUMENT`.

`cn_bind_value` copies a scalar of the types `cn_batch_value` returns: null, bool, int64, float64, decimal, string, bytes, an IRI or blank node term, the date and time types, duration, UUID and vector. A decimal digit string that is empty, holds a non-digit or starts with a zero before other digits, and a blank node label other than `b` and an id, are `CN_ERR_ARGUMENT`. An RDF literal binds with its datatype IRI, `rdf:langString` when it has a language and `xsd:string` when it has neither; the IRI is interned when the statement runs, at each execution, since a bind writes nothing. A literal with both a datatype and a language, or a nonzero pad, is `CN_ERR_ARGUMENT`. A decimal, vector or RDF literal of any size binds, and one whose encoding passes 1,000 bytes is kept as a temp large value. A node, relationship, path, list, set, map or triple is `CN_ERR_UNSUPPORTED`, and a value flagged `CN_VALUE_LARGE` is `CN_ERR_ARGUMENT`. `cn_bind_value_begin` opens a value writer on a parameter name; an unknown name is `CN_ERR_ARGUMENT`, and a second writer on a name while one is open is `CN_ERR_MISUSE`. The writer takes the scalars `cn_bind_value` takes, and refuses the others the same way. The writer logs the value to temp storage as it comes and builds it once it is complete, so its nesting depth has no bound: 20,000 nested lists bind in a few seconds. Each writer call hands its work to a worker and waits for it, about 15 µs, so a list of many small lists or maps costs 40 to 120 µs per item: bind such a value as `CN_TYPE_JSON` text, about 2 µs per item, and flat scalars with `cn_value_writer_scalars`. Errors the value as a whole shows, such as map keys out of order or text that is not UTF-8, are found then, at the last `cn_value_writer_end`, and after one the writer returns that error until it is closed. A value is complete at `cn_value_writer_end` after its outermost container or scalar, which binds it and closes the writer; `cn_value_writer_end` on a key or a container ends that item only. `cn_value_writer_close` discards an unfinished value and leaves the previous one. `cn_value_writer_begin` opens a list, a map or a map key. A map's keys arrive in strictly increasing order of their UTF-8 bytes, the order a map is stored in (04-format.md), so a host sorts its keys first; a key out of that order is `CN_ERR_ARGUMENT`. `cn_value_writer_bytes` sends a large string, bytes or key in pieces, and bytes beyond the declared length are `CN_ERR_ARGUMENT`. A large scalar declared with length `UINT64_MAX` has no known length: it takes any number of bytes and ends at `cn_value_writer_end`, which is how a binding streams a host stream of unknown size.

`cn_stmt_set_u64` takes four options. `CN_STMT_RESULT_CREDIT_BYTES` is a multiple of 65,536 from one batch to `CN_CREDIT_BATCHES_MAX` batches (1 MiB), and the default is two batches. `CN_STMT_PRIORITY` sets the scheduler tickets from 10 to 1,000, and the default is 100. Both apply to the statement's next run. `CN_STMT_TIMEOUT_MS` bounds each execution, counted from the start of `cn_execute` across its `cn_result_next` calls, and each `cn_bind_text` of a `CN_TYPE_JSON` text, counted from its own start: past it the run is cancelled as `cn_cancel` would, polled at most every 10 ms, and the call returns `CN_ERR_CANCELLED` naming the option; 0, the default, sets no bound, and any value is accepted. `CN_STMT_EXPLAIN_GRANT_BYTES` is the grant of `EXPLAIN`'s dry run (12-plan.md): a multiple of 65,536 of at least `MEM_STATEMENT_MIN_SLABS` slabs, or 0 for the default, the grant an admission would give at that moment. Any other option, and a value out of range or not a multiple of 65,536, is `CN_ERR_ARGUMENT`.

A Gremlin value-keyed map returns `CN_TYPE_MAP`. The reader emits the key, then the value of each entry. A scalar key gives `CN_VE_MAP_KEY` with its own type. A container key gives its ordinary event sequence in the key position. An object path returns `CN_TYPE_PATH` and gives ordinary value events between `CN_VE_PATH_BEGIN` and `CN_VE_PATH_END`.

`cn_lob_open` opens a lob on a string or bytes cell of a batch, or on a cell flagged `CN_VALUE_LARGE`: a large decimal reads as its text, the one `cn_value_text` gives a small decimal, a large RDF literal as its lexical form, and a large vector as its element kind, its dimension as u32 little-endian and its elements. A cell of another type is `CN_ERR_TYPE`, and a cell address outside the batch is `CN_ERR_ARGUMENT`. One lob may be open per batch and one per value reader; a second one is `CN_ERR_RESULT_CREDIT` until the first is closed. A lob keeps its batch alive through its parent handle, so the batch's temp large values stay until the lob closes. `cn_lob_size` gives the length, and `cn_lob_read` copies at most `cap` bytes from `offset`. At the end of the value it returns `CN_OK` with `n` 0, and an offset past the end is `CN_ERR_ARGUMENT`. Its reads run as engine tasks. `cn_value_reader_lob` opens the lob of the large scalar or large map key the reader stands on, and is `CN_ERR_MISUSE` anywhere else. `cn_element_open` reads an element's part on a worker and returns a value reader over it. A batch takes any number of open value readers, `cn_element_open`'s included, so a host can open the part of a node it meets inside a list or path while that reader stays open; past the first, each takes a 64 KiB slab of the result's memory, and a result with none left is `CN_ERR_RESULT_CREDIT`. An element that is neither a node nor a relationship is `CN_ERR_TYPE`, and an unknown part is `CN_ERR_ARGUMENT`. A relationship `cn_value` carries its type id in the bytes past its identity, so the host passes the value it got unchanged. `CN_PART_PROPERTIES` gives the properties in the order they are stored, by property id, not sorted by name; a name with several values appears once per value. An absent `CN_PART_PROPERTY` reads as null. The part is read at the batch's view. A read-only autocommit statement's view is its snapshot. An autocommit write that returned rows gets a read-only view begun right after its commit, so its rows are readable after the statement ended. A statement inside a read-only transaction reads at that transaction, which its batches keep after the commit or rollback until the last of them is released. Inside a read-write transaction the part is read through the connection's transaction while it is open, so it sees that transaction's later writes; after its commit or rollback, and in a later transaction, the call is `CN_ERR_HANDLE_CLOSED`. An element deleted after the view stays readable at that view.

For `CN_TYPE_UUID`, `cn_bind_text` accepts 32 hexadecimal digits in groups of 8, 4, 4, 4 and 12 separated by hyphens. Either letter case is valid. Any other spelling returns `CN_ERR_ARGUMENT`. The text form of the result is in lowercase.

## Registration contracts

All four take a determinism flag and a signature as text, in the procedure-signature syntax openCypher and the TCK use (`ns.name(a :: INTEGER, b = 1 :: FLOAT?) :: STRING?`, and `:: (out :: STRING?)` for table forms), parsed by `lang`. Native code has no side effects: it cannot write to the database. Signatures are stored in the function registry of 13-parser-binder.md and used by the binder of every language. A callback may call only `cn_fn_*` on its own context. Any other entry point called from a worker returns `CN_ERR_MISUSE`. Fixed aggregate and table function states are engine bytes of `state_size` (1 to 4,096), so callbacks never allocate.

| Kind | Callbacks | Rules |
|---|---|---|
| Scalar function | `call(ctx, args[], n, out)` | Runs on an engine worker. Must not block, call the API, keep pointers after it returns, or use more than 16 KiB of stack. Arguments and results above 1,000 bytes are passed as readers and writers on the `ctx`. A returned error fails the statement at runtime |
| Aggregate, fixed state | `init(state)`, `step(state, args[])`, `merge(state, other)`, `finalize(state, out)`, with a declared `state_size` of 1 to 4,096 bytes of plain data | The engine owns the state bytes, copies them, writes them to sorter runs and merges them in any grouping; the result must not depend on that grouping |
| Aggregate, collecting | `finalize(ctx, values_reader, out)` | For aggregates whose state grows with the input: the engine collects the argument values per group in a spillable list (in input order, or in the aggregate's `ORDER BY`) and calls `finalize` once per group with a reader over it |
| Table function | `open(ctx, args[], state)`, `next(state, batch_writer)`, `close(state)` | Produces rows for `CALL … YIELD`. `next` fills at most one batch and returns. Runs on a worker under the scalar rules |
| Table procedure | No callbacks: a signature and a table of rows given at registration | The procedure returns the rows whose input columns equal the call's arguments, in table order; a signature with no outputs is a `VOID` procedure. This is the form the openCypher TCK's procedure steps use |

A Gremlin property cell has type `CN_TYPE_PROPERTY`. Its opaque identity in `u.bytes` is borrowed for the same lifetime as a string. A table procedure can use it in an `ANY` column. Registration copies the owner, property key and ordinal, so `element()`, `key()` and `value()` resolve against the calling statement's view after the batch is released. An invalid identity encoding gives `CN_ERR_ARGUMENT`.

A registration lasts until the database closes and is not stored in the file. A name the registry already holds, the host's or the engine's, is `CN_ERR_ARGUMENT`. A signature is at most 65,472 bytes, one chunk allocation, because the registry keeps each name contiguous. A scalar function's signature ends in `::` and one type, and every language calls it. A table procedure's ends in `:: (outputs)` or `:: VOID`, and `CALL` in openCypher and GQL calls it. Arguments reach `call` as batch cells do: decimal digits, blank node labels and RDF literal parts are filled, and a value above 1,000 bytes is flagged `CN_VALUE_LARGE`; `cn_fn_arg_read` reads a string or bytes argument of any length (`CN_ERR_TYPE` for another type). The result is `*out`, copied before `call` returns, or the bytes given to `cn_fn_result_append`, which build a string or bytes value of any length as the signature's result type says, or the value written through the writer `cn_fn_result_writer` gives. That writer takes the calls a bind's writer takes, only inside the call and on its thread, and the value must be whole when `call` returns (`CN_ERR_MISUSE` otherwise). A result of a type the signature does not declare is `CN_ERR_TYPE`, a string in `*out` that is not UTF-8 is `CN_ERR_ARGUMENT`, and an RDF literal with a base direction is `CN_ERR_UNSUPPORTED`. A call that returns an error fails the statement with that code, `EXEC_DETAIL_HOST_FUNCTION`, and the message given to `cn_fn_error`; a returned status that is no error is `CN_ERR_MISUSE`. A table procedure's cells are checked against the signature's column types at registration (`CN_ERR_TYPE`). A table procedure's cell and a `cn_fn_row` cell take what a bind takes, and also a node or relationship as `cn_batch_value` lent it, which the call yields as that element. A call compares only the arguments it gives, so an argument left to its default matches every row; null equals null, and other values compare as openCypher's `=`. A table procedure has at most 1,365 outputs, one slab of values for a row. A table function's signature ends in `:: (outputs)`, and `CALL` in openCypher and GQL calls it as it calls a table procedure. For each input row its state is `state_size` zeroed bytes, `open` gets the arguments, and `next` is called until it sets `done`; `close` runs once `open` has succeeded, when `next` is done or when the statement stops first. `cn_fn_row` checks each cell against its output column (`CN_ERR_TYPE`, `CN_ERR_ARGUMENT` for a wrong count) and copies the row; `CN_EOF` means the batch is full and the row was not taken: `next` returns and offers that row again on its next call, whatever it set in `done`. `cn_fn_row` outside a table function, and `cn_fn_result_append` or `cn_fn_result_writer` inside one, are `CN_ERR_MISUSE`. A table function's argument text (decimal digits, blank node labels, a datatype IRI) is at most 65,472 bytes, one chunk allocation (`CN_ERR_TYPE_UNREPRESENTABLE`). An aggregate's signature ends in `::` and one type, and openCypher calls it. A fixed-state aggregate needs `step`, `merge` and `finalize` and a `state_size` of 1 to 4,096; its state starts as zeroed bytes, then `init` when given, and an empty input gives `finalize` over such a state. A collecting aggregate has `state_size` 0 and needs only `finalize`, which gets a null state and reads its group as argument 0: a list whose items are the argument, or the list of the arguments when the signature takes other than one, nulls kept. `cn_fn_result_append` and `cn_fn_result_writer` in `step` or `merge` are `CN_ERR_MISUSE`. `cn_fn_arg_reader` gives a reader over any argument, scalar or container, large or not, until the callback returns; opening an argument again starts it over.

Functions registered by a binding from Java or Python code are not supported: host-language code never runs on engine threads. Stream providers (bound host sources and sinks, Arrow streams) are different: they are called on the host thread that is inside the API call, through the scheduler's handoff slot. A sink whose `finish` is called with `commit = 0` must discard every byte it received: an export can fail after output began (19-import-export.md). A provider callback, an Arrow allocator call and an interrupt poll run on a host thread that is inside an API call for a statement; any entry point they call, on any connection, returns `CN_ERR_MISUSE` (a thread-local mark set around each callback), so a callback can never park the thread that serves the outer statement.

## In-memory database

`cn_open` with a null or empty path, or with the path `:memory:`, opens a private, unnamed database. It is the same engine with the same file format, held in a file of the temp subsystem. That file is in the private temp directory of 02-os.md and is opened delete-on-close or unlinked at creation, so it disappears at close and at any crash. Each such open is a new database, and two opens never share one.

- Memory: the same arena, cache and limit `L` as any database. Pages that do not fit the cache are written to the temp file and read back, so the database can be larger than RAM, up to `temp_max_bytes`, which it shares with the statements' temp streams. `CN_ERR_TEMP_FULL` is its disk-full error. `temp_bytes` counts the file and the temp streams.
- Durability rules it skips: there is no sync anywhere (P5, C5, C6, C7 and creation), so commits are acknowledged after their batch is written and survive nothing. There is no durable creation check and no recovery. Commit outcomes are answered only while the database is open. Checkpoints still run to recycle the log run, without syncs.
- File-identity rules it skips: no path identity, no registry entry, no alias open, no lock, no read-only mode, and no `CN_FS` check on its own file. The fork rule still applies to its descriptor, as to any temp file.
- Everything else is the same: transactions, isolation, statement atomicity, spilling, result credit, and all query languages.

## Error codes

Codes are stable numbers grouped by hundreds. Every status the engine uses is in this list. `CN_ERR_BUSY` is returned only where a retry can succeed. A limit that no retry clears, such as the handle generation floor, returns `CN_ERR_ID_SPACE`.

| Group | Codes |
|---|---|
| 1xx open and file | `CN_ERR_LOCKED`, `CN_ERR_ALREADY_OPEN`, `CN_ERR_RUNTIME_MISMATCH`, `CN_ERR_NOT_LOCAL`, `CN_ERR_FS_UNVERIFIED`, `CN_ERR_SECTOR_SIZE`, `CN_ERR_FORMAT_VERSION`, `CN_ERR_FORMAT_FEATURE`, `CN_ERR_CORRUPT_ROOT`, `CN_ERR_CORRUPT_LOG`, `CN_ERR_CORRUPT_PAGE`, `CN_ERR_CORRUPT_TRUNCATED`, `CN_ERR_RECOVERY_REQUIRED`, `CN_ERR_LIMIT_TOO_SMALL`, `CN_ERR_OS_COMMIT`, `CN_ERR_NO_ENTROPY`, `CN_ERR_IO`, `CN_ERR_FILE_EXISTS` |
| 2xx resources | `CN_ERR_MEMORY_LIMIT`, `CN_ERR_TEMP_FULL`, `CN_ERR_CORRUPT_TEMP`, `CN_ERR_DISK_FULL`, `CN_ERR_BUSY`, `CN_ERR_RESULT_CREDIT`, `CN_ERR_CATALOG_FULL`, `CN_ERR_ID_SPACE` |
| 3xx transactions | `CN_ERR_CONFLICT`, `CN_ERR_SERIALIZATION`, `CN_ERR_TXN_ABORTED`, `CN_ERR_SNAPSHOT_EXPIRED`, `CN_COMMIT_UNKNOWN`, `CN_ERR_IO_HALTED`, `CN_ERR_FOREIGN_TOKEN` |
| 4xx statements | `CN_ERR_SYNTAX`, `CN_ERR_SEMANTIC`, `CN_ERR_TYPE`, `CN_ERR_ARGUMENT`, `CN_ERR_CONSTRAINT`, `CN_ERR_ENTITY_NOT_FOUND`, `CN_ERR_UNSUPPORTED`, `CN_ERR_UNKNOWN_ZONE`, `CN_ERR_INDEX_VERSION`, `CN_ERR_JOB_VERSION`, `CN_ERR_CANCELLED`, `CN_ERR_FILE_ACCESS_DENIED` |
| 5xx API use | `CN_ERR_HANDLE_CLOSED`, `CN_ERR_MISUSE`, `CN_ERR_FORKED`, `CN_ERR_BUSY_CONNECTION`, `CN_ERR_ARROW_SCHEMA`, `CN_ERR_TYPE_UNREPRESENTABLE`, `CN_ERR_NOT_ALLOWED` |
| 6xx import and export | `CN_ERR_IMPORT_CORRUPT`, `CN_ERR_IMPORT_LIMIT`, `CN_ERR_EXPORT_LOSSY`, `CN_ERR_UNSUPPORTED_RDF12` |
| 9xx internal | `CN_ERR_INTERNAL`: never expected; carries a location code |
| Not errors | `CN_OK`, `CN_EOF` |
| Never returned to the host | `CN_PENDING` (an operator has no batch yet), `CN_CALL` (an operator asked for one of its sub-plans; never leaves `exec`), `CN_WAIT` (a task parks on its wait descriptor), `CN_ERR_NO_GRANT` (answered by spilling), `CN_ERR_NO_FRAME` (answered by releasing pins and retrying), `CN_ERR_LOG_FULL` (answered by a checkpoint), `CN_ERR_NOT_FOUND` (a directory lookup inside `os`) |

Messages never include file contents or values beyond an 80-byte escaped sample, and never include parameter values, except the name of a label, type, property, option, algorithm or metric that a procedure refuses, in at most 64 bytes. A file error of a statement names the path only when the path is literal text of the statement; a path given as a parameter is named by the parameter's name.

## Data structures

| Structure | Size | Account |
|---|---|---|
| Handle table | 32 bytes per slot (state word, object pointer, parent slot, kind and pad), `min(2^20 − 1, connections_max + statements_max × (3 + 3 × CN_CREDIT_BATCHES_MAX) + 64)` slots | `ACC_FIXED` |
| Database object | 512 bytes | `ACC_FIXED` |
| Connection object | 512 bytes + its request slot | `ACC_FIXED` pool of `connections_max` |
| Statement and result objects | 256 bytes each, in the statement's control slab | Statement grant |
| Batch | 1 slab | The statement's grant; `mem_account_retire` at the statement's close while the host holds batches |
| `cn_error` | 792 bytes, 8-aligned: the error with a language code of at most 63 bytes, and a diagnostics block with the kind, the offending name and 3 suggestions of at most 64 bytes each | Caller memory |
| Event ring | 910 slots of 72 bytes (the event and a sequence word) and a read cursor: one slab per database | `ACC_FIXED` |
| Template list | Names and texts in a paged list on temp pages | Temp |
| `cn_value` | 48 bytes | Caller memory |

## Invariants

1. If a call fails, no caller-visible state is changed except the error object.
2. No object's memory is released while one of its child handles is live.
3. Closing the last database handle releases its descendants, file lock and temp directory once pending calls finish. The last database to close ends the runtime.
4. `cn_cancel` returns in bounded time, whatever the engine is doing. It only cancels the call that is running on the connection at that moment and is not kept for a later one: sent between `cn_prepare` and `cn_execute`, or between any two calls, it returns `CN_OK` and has no effect.
5. Every statement, whether literal or prepared with parameters and whatever its language, takes the same path: compile, check, plan and execute.
6. The engine performs no file access on behalf of a statement unless the database's `file_access` setting and grants allow it (23-security.md).
7. A stale or forged handle value never reaches an object of another kind or generation.
8. No host stream callback runs on an engine worker, and no host-language code runs on one at all.
9. No callback (registered function, stream provider, Arrow allocator, interrupt poll) can enter the API except through `cn_fn_*` on its own context.

## Memory and spill

Handles are slots of a fixed table; objects come from fixed pools or the statement's control slab. A host that never releases batches hits `CN_ERR_RESULT_CREDIT`; one that never closes statements hits `statements_max` (`CN_ERR_BUSY`). Neither can push the engine over its limit. `cn_result_next` takes the batch's slot before a batch leaves the result's queue: with the table full it is `CN_ERR_BUSY`, and the next call returns the same batch. A statement closed while the host still holds batches retires its account (`mem_account_retire`, 01-memory.md): the batches keep their slabs and the account closes when the last is released. A host thread whose admission has waited 10 ms looks through the handle table for an open result with no call running on it, and runs a task that takes it through `exec_stmt_park_step` and gives back its unused grant (`mem_grant_park`, 01-memory.md); it goes on to the next one while the admission still waits. The task holds the result's lock, as a call on it does, so a fetch, a cancel or a close at the same time comes before or after it. One thread sweeps at a time, and `cn_result_close` waits for a sweep under way, so that the last reference is the closer's and `cn_close` returns with the file closed. The next fetch from a parked result waits for its memory as a statement does: where a statement gets `CN_ERR_BUSY`, so does the fetch, the result stays where it was, and the call can be made again. A finished result and a close need no memory back. Aggregate states are bytes inside sorter records; collecting aggregates use spillable lists.

## Failure modes

| Failure | Result |
|---|---|
| Use after close, a recycled slot, wrong thread interleaving on one connection | `CN_ERR_HANDLE_CLOSED`, `CN_ERR_BUSY_CONNECTION` |
| Host forgets to release a handle | The file stays locked; `cn_db_open_handles` shows what is open |
| `cn_commit`, `cn_execute` or a GQL `COMMIT` returns `CN_COMMIT_UNKNOWN` | The connection accepts only `cn_disconnect`; the caller reopens and calls `cn_commit_outcome` |
| Struct from a newer header with unknown flags or a nonzero unknown tail | `CN_ERR_MISUSE` naming the field |
| Handle generation floor would pass 2^40 | `cn_open` returns `CN_ERR_ID_SPACE` |
| A callback calls the API | `CN_ERR_MISUSE`; the outer statement continues |
| A registered function returns an error or an invalid value | The statement fails at runtime with the function's name; a value outside the declared result type is `CN_ERR_TYPE` |

## Tests

- `u_api_engine_scan_props`: on the real engine, filters, aggregates and `ORDER BY … LIMIT` over node properties read inside the `Scan` give the same rows as point reads, with and without a label. This covers missing and removed properties, deleted nodes, a 1,500-byte value, an undrained delta over a drained base, and a transaction's own uncommitted writes before and after its rollback. It also covers comparisons that let a cursor pass over base leaves: `<`, `>=` with the constant on the left, `=`, a float against integers, and a string, with and without a label.
- `u_api_engine_node_by_id`: on the real engine, `id(n) = value` finds the node for a constant and for a parameter bound as an integer or as a float equal to the id. It finds no node for a string, an unused id, a label the node lacks or a deleted node. Two ids name the ends of a relationship to create.
- `u_api_engine_plan_kept`: a prepared statement executed 10,000 times compiles once (`api_stmt_compiles`, a test hook) and gives each execution the rows of its own parameter. A parameter of another type, a catalog change between two executions, and every execution inside a transaction that changed the catalog compile again. Nothing compiled in that transaction is kept.
- `u_api_engine_schema`: on the real engine `CREATE INDEX` and `CREATE CONSTRAINT` with a name or a generated one, `IF NOT EXISTS`, a taken name, `DROP` with and without `IF EXISTS`, a property of another variable and a build inside an explicit transaction; a uniqueness build over a duplicate fails with `CN_ERR_CONSTRAINT` naming the constraint and both nodes; `CREATE` and `SET` of a held value fail on one and on two properties; `IS NOT NULL` and `IS NODE KEY` reject missing properties on build, creation and removal; relationship indexes and uniqueness.
- `u_api_engine_index_writes`: an index on 6,000 nodes answers `=`, a string and `IN` with repeated, null and float items as a filter over every node does, with a `Seek` (`api_stmt_plan_has`, a test hook), after `CREATE`, `SET`, `REMOVE`, `DELETE`, a label added and one removed, inside the writing transaction and after its rollback, and after a drop and a new build over the changed rows.
- `u_api_engine_index_plan`: a kept plan compiles again when an index on its property is created, and seeks; and again when it is dropped, and scans.
- `u_api_engine_unique_writers`: a constraint declared on no rows refuses a value held twice in one statement and in one transaction, whose transaction is then abort-only; a value written by another active transaction gives `CN_ERR_CONFLICT`, and after that one commits, `CN_ERR_CONSTRAINT`.
- `u_api_engine_id_seek`: `id(n) IN` a list with repeated, null, float, string and unused items, and `elementId(n) =` a constant or a parameter, find nodes with a `Seek` on `KS_NODE`; a label the node lacks, an element id of another graph, a malformed or overflowing one, and `id(n)` compared with an element id give no row.
- `u_api_engine_drain`: autocommit writes take the delta past its cap, a maintenance task starts (`api_db_delta`, a test hook) and brings the delta back under the cap while statements keep running; every node, value and relationship written is read back, the relationships from both ends, before the close and after a close that may cancel the task and a reopen. `KS_IN`, whose delta rows hold the null that a put without a value carries, is among the drained trees.
- `u_api_drain_disk_full` (`unit_api_sim`): a drain that fails with `CN_ERR_DISK_FULL` while the delta is above twice its cap refuses new writers with that status; once the disk has room, a refused writer starts the drain itself and a later `cn_begin` succeeds and commits, with no other commit in between.
- `u_api_engine_open_small`: 13,000 nodes with a relationship each, given a 900-byte value four times past the delta's cap at 64 MiB, so the cache fills the arena between statements; the file, its pages in use more than the smallest limit `cn_open` accepts, opens again at exactly that limit with one worker, and a scan, a traversal and a write give the right rows.
- `u_api_engine_two_databases`: two databases open at once at 1 GiB each take statements, close in both orders and reopen with their rows, and a third opens while the second stays open.
- `u_api_engine_count_scan`: `count(*)` and `count(n)` over all nodes and over a label equal `sum(1)` after creates, deletes, label changes, inside a transaction with its own uncommitted changes, on a second connection that must not see them, after a rollback, a commit and a reopen.
- `u_api_engine_param_large_value`, `u_api_engine_param_large_writer`: a 2 MiB string and a 2 MiB bytes value bound with `cn_bind_value`, and one streamed through the value writer, come back equal through a lob handle from two executions of `RETURN $p` without a second bind.
- `u_api_engine_rebind_large`: a 100,000-byte string bound to one parameter 50 times, executed now and then, keeps the temp space at one value's extents: a parameter bound again gives its old temp large value back at the bind (at the next bind after an open result closed, when one was open), a small value after a large one gives the large one back, and the statement's close leaves nothing. The reused extents make a staged value's root temp page 0, which the value head accepts.
- `u_api_engine_large_list`, `u_api_engine_large_map`, `u_api_engine_large_collect`, `u_api_engine_large_nested`, `u_api_engine_large_deep`, `u_api_engine_large_skip`, `u_api_engine_nested_large`: a list, a map and a `collect()` above 1,000 bytes come through the value reader event by event (a list holding two 2 MiB strings and small items, a map with a 2 MiB value, 100,000 integers, long containers inside long ones ten deep, a skip), each 2 MiB string read whole through `cn_value_reader_lob` and compared byte by byte; a reader call while that lob is open is `CN_ERR_MISUSE`.
- `u_api_engine_large_path`, `u_api_engine_large_items`: a path of 100 relationships, as a cell and inside a large list, reads as the path events of its nodes and relationships in order; a vector of 200 elements reads through the large-value reader as a cell, a list item and a map value, and a vector of 3 as a cell with its element kind, dimension and elements.
- `u_api_engine_release_reuse`: the same 8,000 nodes rewritten past the delta's cap six times, each rewrite drained and its maintenance task ended: after the second, the file does not grow, since each task waits for a checkpoint over its frees and releases them; every rewrite reads back.
- `u_api_engine_commit_after_drain`: with checkpoints held, a rewrite past the delta's cap is drained and its maintenance task waits for a checkpoint for space; a second rewrite commits while that task runs, and the task drains it before it ends once checkpoints go on.
- `u_api_engine_read_during_drain`: the same 8,000 nodes rewritten past the delta's cap three times; one node read by its key and all of them counted, again and again while the maintenance task drains and trims and 200 times after the delta is back under its cap: every read gives the rewrite, never an older value.
- `u_api_engine_statements`, `u_api_engine_parameters`, `u_api_engine_reopen`, `u_api_engine_transactions`, `u_api_engine_isolation`, `u_api_engine_batches`, `u_api_engine_open_rules`, `u_api_engine_open_refusals` (target `unit_api_engine`, on real files): openCypher statements through `cn_execute` with every value kind read back through batches and the value reader; parameters bound by value and by text, an unbound one, one open result per statement and a syntax error's position; data read after close and reopen, with the create and must-exist flags; an open at 64 MiB with 16 workers, a creation that fails for a missing `temp_dir` and leaves no file, a creation on NTFS without `CN_OPEN_ALLOW_UNVERIFIED_FS` that is not `creation_unverified`, and on another file system (a test fault) one that fails with `CN_ERR_FS_UNVERIFIED` and leaves no file, then succeeds with the flag as `creation_unverified`, a zero-length file made a database by a default and a create-only open, and a file of four bytes and 1 MiB files with a record in slot A, between the slots or past them refused byte for byte untouched by read-only, default, must-exist and create-only opens; an explicit transaction over several statements, a rollback, a read-only transaction refusing a write and a disconnect rolling back; a second connection that sees a write only after its commit; more rows than the credit, typed columns, and a batch released after its result, statement and connection were closed. A path whose directory is missing is `CN_ERR_IO`, a `log_bytes` below 262,144 is `CN_ERR_ARGUMENT` with a message naming the option, and a directory path is `CN_ERR_FILE_ACCESS_DENIED` with `CN_DETAIL_NOT_REGULAR` at once with no busy limit; a write on a read-only open is `CN_ERR_NOT_ALLOWED`, also in a transaction; the statement after a failed write in a transaction is `CN_ERR_TXN_ABORTED` with a message that says to roll back.
- `u_api_admin_token`, `u_api_admin_outcome`, `u_api_admin_misuse`: a transaction's token is `CN_ERR_MISUSE` before its first write, in a read-only transaction and with no open transaction; it is stable across writes; its outcome is in progress before the commit, committed with the commit's sequence after it and after a reopen, not committed after a rollback or for a forged id or nonce, and `CN_ERR_FOREIGN_TOKEN` for another database's token.
- `u_api_value_writer_scalars`, `u_api_value_writer_nested`, `u_api_value_writer_stream`, `u_api_value_writer_unfinished`, `u_api_value_writer_misuse`, `u_api_value_writer_second`, `u_api_value_writer_finalized`: a parameter written through the value writer reads back equal, as scalars, as nested lists and maps and as a string and a bytes value above 1 MiB written in pieces; a writer closed unfinished leaves the previous value; a second writer on the same name is `CN_ERR_MISUSE` until the first closes; writer calls after the statement closed are `CN_ERR_HANDLE_CLOSED`.
- `u_api_stmt_set_u64`: each statement option accepts its documented values and refuses the others.
- `u_api_stmt_timeout`: a run past `CN_STMT_TIMEOUT_MS`, with and without a host poll, ends `CN_ERR_CANCELLED` naming the option; a bound that is not reached, and 0, change nothing.
- `u_api_template_late_write`: a GraphQL document with a query and a mutation as a template: the query runs, the mutation is `CN_ERR_NOT_ALLOWED` alone and in a read-write transaction, and also on a connection restricted to reads inside such a transaction; nothing is written.
- `u_api_template_languages`, `u_api_template_names`, `u_api_template_parse_error`, `u_api_template_read_only`, `u_api_template_parameters`, `u_api_template_templates_only`, `u_api_template_many`, `u_api_template_long_text`, `u_api_template_lifetime`, `u_api_template_misuse`: templates are added, prepared and run in each front end. A duplicate name and an unknown name are `CN_ERR_ARGUMENT`. A text that does not parse is refused at the add with its syntax error. A text that writes is `CN_ERR_NOT_ALLOWED` at the add. A templates-only connection refuses free text and prepares templates, including ones added later. 5,000 templates work, and so does one of 2 MiB. A close with templates and a prepared statement leaks nothing.
- `u_api_template_graphql_response`: a GraphQL template runs over nodes written before and after a reopen. Its stored schema is a large value with a field and a property key of 100,000 bytes. The template filters on the long field and gives one row and one column named `response`, the JSON text of the response.
- `u_api_engine_gremlin_label_param` (target `unit_api_engine`): `g.V().hasLabel(x).count()` prepared with `x` unbound gives 3 for `P`, 2 for `Q` and 3 for `P` again. An integer bound to `x` fails with `CN_ERR_TYPE`.
- `u_api_engine_gremlin_call` (target `unit_api_engine`): `g.call('algo.wcc')` gives 4 rows, its `component` values dedup to 3, `call()` after `V()` with a map argument gives 4 rows, `with('name', 'wcc')` gives 1 row, and an unknown procedure name fails `CN_ERR_SEMANTIC`.
- `u_api_engine_gql_graphs` (target `unit_api_engine`): GQL `CREATE GRAPH`, a duplicate name, `USE`, a kept plan that follows `SESSION SET GRAPH`, a 40,000-byte graph name across `CREATE GRAPH`, `USE` and the session, `LIKE`, `DROP GRAPH`, refused features as 0A000, a syntax error as 42000, a division by zero as 22012, and a prepare with language id 3, which no language uses, fails `CN_ERR_ARGUMENT`.
- `u_api_engine_gql_transactions` (target `unit_api_engine`): `START TRANSACTION` … `ROLLBACK` leaves nothing, and a program's `COMMIT` keeps its writes. A second `START` is 25G01, and a write in a `READ ONLY` transaction is 25G03. `SESSION CLOSE` rolls back, and a `COMMIT` after a statement with rows returns those rows.
- `u_api_engine_graphql_nested_values` (target `unit_api_engine`): a mutation writes a `[[Int!]]` list and a custom scalar `J`, returned as JSON and matched by `eq` filters; a list or object where a String is wanted fails `CN_ERR_SEMANTIC`; an `lt` filter on a `Float` field with a float literal of more than 63 bytes gives no rows; introspection reports `LIST` of `LIST` of `NON_NULL`.
- `u_api_engine_graphql_shared_item` (target `unit_api_engine`): two nodes related to the same third node each show it with the items below it.
- `u_api_engine_graphql_introspection_query` (target `unit_api_engine`): the introspection query of GraphiQL and graphql-js answers whole, with the deprecated items; enum values, input fields and arguments in schema order; a list that a kind of type lacks is null, and one that is empty is `[]`.
- `u_api_engine_graphql_variables` (target `unit_api_engine`): a variable bound by name with `cn_bind_value`; left unbound it takes its default, bound it overrides it, a value beyond 32 bits for an `Int` fails `CN_ERR_SEMANTIC`, and one string bound where a list is wanted is a list of one.
- `u_api_engine_large_literals`: a 100,000-byte map key reads through `cn_value_reader_lob`; a list item of a statement prepared in 4 KiB pieces reads back whole in 4,096-byte pieces; a Gremlin string literal of 100,000 bytes written as a property reads back whole, one of 2,000 bytes is returned, and a 5,000-digit decimal comes back as a large value; `math()` over a 100,000-byte expression naming a 100,000-byte step label gives 6.0, and over 20 step labels 60.0.
- `u_api_engine_empty_commit`, `u_api_engine_fixed_cells`: a transaction that ran no statement commits with `CN_OK` and no commit sequence, and one that wrote gets one. A duration and a date read through `cn_batch_value` give their fields.
- `u_api_engine_long_names_write`: a property key and a parameter name of 100,000 bytes each, bound by name, write a node that a later count finds.
- `u_api_engine_bind_terms`: a decimal, a 3-element vector and a blank node bound by `cn_bind_value` read back with their parts, and so do a decimal and the vector as list items through a value writer. A decimal with a leading zero and an RDF literal with both a datatype and a language are refused. A 300-element vector binds.
- `u_api_engine_bind_large_scalars`: a 3,000-digit decimal and a 300-element vector, bound by `cn_bind_value` and as list items through a value writer, read back through their lobs. The decimal gives its plain text, a 2,500-digit one with scale −5 gives its text with an exponent, and the vector gives its body.
- `u_api_engine_bind_literal`: an RDF literal of a datatype no statement interned and a language-tagged one, both bound by `cn_bind_value`, read back with their datatype IRIs over two executions.
- `u_api_engine_literal_writer` checks inline and spilled lists of literals returned by a host function. It also checks a map holding four RDF literals and a list of 300 literals, written through value writers, and a 5,000-byte literal bound by `cn_bind_value`. These read back with their lexical forms, datatypes and languages over two executions. An integer bound later in the list's place reads back as the integer.
- `u_api_engine_decimal_far_scales`: decimals at scales 2^62 and −2^62 bind, read back and print with their exponents.
- `u_api_engine_lob_rdf_literal`: a SPARQL literal of 3,000 characters is a large RDF term, and its lob is its lexical form.
- `u_api_engine_host_procedure` runs the TCK's table procedure forms: rows matched on two arguments in table order, a call per input row of an UNWIND, null matching null, a VOID procedure passing its input rows, and a 100,000-byte output cell. Registrations are refused for a taken name, a cell of the wrong type, a bad signature and a scalar result type.
- `u_api_engine_host_table_function`: a table function over 5,000 rows across batches with a row given back by `CN_EOF` and a 2,000-byte cell, a call per input row, a call stopped by `LIMIT`, failures in `open` and `next` carrying the host's message, a row of the wrong width, `cn_fn_row` in a scalar function, and refused registrations; every opened call closed.
- `u_api_engine_host_function` covers scalar functions with a 100,000-byte argument read in pieces and a 200,000-byte result appended, a default argument, the user pointer, null in and out, a failure carrying the host's message, a result of an undeclared type, and a name registered twice.
- `u_api_engine_host_result_writer`: the result writer writes a list result holding a map and a list, and another list of 100,000 items. A writer left open fails the statement with `CN_ERR_MISUSE`.
- `u_api_engine_long_schema_names`: an index and a unique constraint, each with a name of 100,000 bytes, are created. After a reopen they refuse a second index of that name, enforce uniqueness, and drop by name.
- `u_api_engine_bind_long_item`: a list with a 2,000-byte string item is bound through a value writer and read twice through a value reader, with the long item read through its lob.
- `u_api_engine_bind_json_nested`: members in any order over lists of lists of objects and empty objects read back; 1,500,000 objects in an array bind at a 32 MiB limit; malformed text inside a nested object is refused.
- `u_api_engine_bind_json_cancel`: a JSON bind of 1,500,000 objects in an array, and in one object, ends `CN_ERR_CANCELLED` on the connection's poll, on a `cn_cancel` from another thread and past `CN_STMT_TIMEOUT_MS`; the parameter keeps its value, no temp bytes stay, the next bind works; a `cn_cancel` before the bind does nothing.
- `u_api_engine_bind_json`: JSON objects with members in any order and escapes decoded, int64, decimal and float64 numbers, a 1,000-level nesting, a 20,000-item array and a 100,000-character escaped string bound through `cn_bind_text`; malformed text, a scalar and a repeated key refused; a 5,000-byte `CN_TYPE_STRING` text bound.
- `u_api_engine_vector_text`: `cn_value_text` runs on f32, f16 (with a subnormal), i8 and f64 vectors, plain and JSON, from an offset, on an empty vector, and on a vector cell from a statement. An unknown element kind is refused.
- `u_api_engine_wide_statement`: a statement has 10,000 parameters and 10,000 result columns. Every parameter is named and bound, and the last parameter and column are read by name. Cells are read on both sides of the 511th column, and a 600-byte string from a row's overflow body is read whole.
- `u_api_engine_bind_unknown_length`: a 70,000-byte string of unknown length is streamed as a parameter and a short one as a list item, each ended by `cn_value_writer_end`.
- `u_api_engine_unbound_name`: `RETURN $missing` fails with `CN_ERR_SEMANTIC` naming `missing`, with a message.
- `u_api_engine_syntax_name`: `RETRUN 1` fails with `CN_ERR_SYNTAX` at byte 0, naming `RETRUN` and suggesting `RETURN`.
- `u_api_engine_rdf_values`: SPARQL quads are written before and after a reopen, and the second write names a new datatype. `cn_batch_value` reads decimals with their digits, scale and sign, RDF literals with their lexical form, datatype IRI and language, and a blank node with its label. A cell read twice lends the same digits, and a value reader on a decimal and a literal lends the same parts. `cn_value_text` prints each of them, plus host decimals on both sides of the scientific threshold, and a bad digit string is refused.
- `u_api_engine_sparql_long_iris`: SPARQL IRIs of 100,000 bytes, written in full, as a prefixed name and relative to `BASE`, filter quads written before and after a reopen and read back whole. A 2,000-byte string has its length.
- `u_api_engine_sort_long_keys`: `ORDER BY` runs over 50,000-byte strings that differ in their last bytes or are prefixes of one another. It sorts ascending, descending, with a second key and with `LIMIT`, with short keys mixed in before, after and between the long ones, on 60 long rows among themselves and on 2,500 rows over several batches.
- `u_api_engine_many_labels`: nodes are created with 200 and 5,000 labels, written in descending order with one label twice. Adding a label changes the count by one, adding it again by zero, and removing another by one. The labels are counted, unwound and matched by scans before and after a reopen. A scan that tests each node's labels (`n:L7 OR n:Nope`, `n:L4999 AND NOT n:L3`, `NOT n:L4999`) passes the node with 5,000 labels.
- `u_api_engine_many_writes`: one `CREATE` of 700 nodes and 699 relationships (1,399 steps), alone and under three rows, counted before and after a reopen.
- `u_api_engine_held_batch`: a batch held after its result and statement are closed keeps only its own slabs: at 5/4 of the smallest limit the next statement runs, at the smallest it runs or fails with `CN_ERR_MEMORY_LIMIT` at once, and the held string still reads back.
- `u_api_engine_many_databases` keeps 32 in-memory databases open. A 33rd open reports `CN_ERR_BUSY` and an existing connection still reads. Closing one database makes room for another.
- `u_api_file_pool_budget` opens 32 in-memory databases: every block of the OS layer's file pool past its first comes from the runtime's memory account, the OS gives none, and once the last database closes no such block is left.
- `u_api_engine_limit_stops`: `UNWIND range(1, 10^12) ... LIMIT 3` returns in a transaction of its own and inside a read-write transaction after a write; a `CREATE` below a `LIMIT 2` still writes all 50 rows.
- `u_api_engine_sparql_long_terms`: quads whose predicate and object are terms of 990, 1,100 and 9,000 bytes; every scan of the quads reads them back with their lengths and a pattern naming one finds its quad, before and after a reopen.
- `u_api_grammar_export`: an empty database, then 2,000 labels, a type and a property key in base trees and more of each in the delta after a reopen, listed with each kind in name byte order and quoted as openCypher quotes them, four labels whose first 600 bytes are the same listed in byte order, the SPARQL, Gremlin and GQL productions first as `name ::= body`, a null text for a name SPARQL cannot spell, and the refusals: a null `out`, a value that is no language, a templates-only connection and a closed one. The rows held while the result is full stay past the turn without a pinned page, since the names are copied out (`val_builder_keep`).
- `u_api_template_list`: an empty list, then templates in three languages listed in the order added with their names, languages and texts, a 40,000-byte name and a 2 MiB text read back whole, the same list on a templates-only connection, and a null `out` and a closed connection refused.
- `u_api_template_pieces`: a 3 MiB template added in pieces of cycling sizes is prepared and run; the refused piece calls leave no template behind.
- `u_api_prepare_pieces`: a 3 MiB statement added in pieces of cycling sizes runs, its one large string reads back through `cn_lob`, and a second end is `CN_ERR_HANDLE_CLOSED`.
- `u_api_prepare_error_position`: the syntax error of `MATCH (n) RETRUN n` is at byte 10 whatever the piece size.
- `u_api_prepare_refusals`: each documented refusal of begin, append and end, and the restriction placed after a builder began, leave the other handles as they were.
- `u_api_prepare_mixing`: a template builder and a statement builder refuse each other's ends and appends, and each then completes.
- `u_api_prepare_abort`: an abandoned builder holds its connection and database until it is aborted. The handle count shows it before the abort, the abort frees it, and a second abort is accepted.
- `u_api_prepare_long_name`: a template name of 40,000 bytes added in pieces is found by its whole name, and adding it a second time is `CN_ERR_ARGUMENT`.
- `u_lob_stored_pieces`: a 3 MiB string and 3 MiB of bytes stored as node properties read back in pieces through `cn_lob`.
- `u_lob_literal_reverse`: a 2 MiB string literal, reversed by `reverse()`, reads back in pieces through `cn_lob`.
- `u_lob_template_text`: a large string written in a template's text reads back in pieces through `cn_lob`.
- `u_lob_small_and_args`: a small string through `cn_lob`: the read at the end gives `CN_OK` with 0 bytes, a read past it and the null arguments are refused, and so are an open on a cell that is not a string, one with a bad address, and a closed batch.
- `u_lob_outlives_statement`: a lob reads on after its result and statement are closed and after its batch is released; opening a lob on the released batch is `CN_ERR_HANDLE_CLOSED`.
- `u_lob_value_reader`: `cn_value_reader_lob` opens the lob of a large scalar at its position and is `CN_ERR_MISUSE` at any other position and after the value ends.
- `u_lob_element_args`: `cn_element_open` refuses a null element or `out` and a value that is not a node or relationship.
- `u_api_engine_element_open`: a node's labels, properties (small and a 2,000-byte one read through its lob) and single properties, an absent one as null, and a relationship's type and properties, from cells, a list item and a path step; a second element opened while a reader is open; an autocommit write's own returned node.
- `u_api_engine_element_many`: 400 properties, one with a 1,500-byte name, and three labels, past an inline value, read in full.
- `u_api_engine_element_view`: a node deleted by another connection after the batch's view reads as before at that view; inside an explicit transaction a part sees that transaction's later write, and after the commit and in a new transaction the call is `CN_ERR_HANDLE_CLOSED`.
- `u_api_engine_element_read_only_view`: a batch of a read-only transaction, kept after its result and statement closed, reads the property as it was after the transaction's commit and after its rollback, while another connection changes and then deletes the node; once the batch is released the database closes with no handle left.
- `u_api_engine_column_types`: `cn_result_column` gives an `UNWIND` column the type of its list's items, null aside (integers from `range` and a literal, booleans, floats, strings, a nested `UNWIND`), and `CN_TYPE_ANY` for mixed items, a parameter item and a float power next to an integer.
- `u_api_interrupt` (`tests/unit/api_engine/interrupt.c`): a poll callback returns nonzero while `cn_execute` parks: `CN_ERR_CANCELLED`, and a write cancelled inside an explicit transaction leaves nothing after the rollback; a commit that waits for nothing returns its real outcome (`CN_OK` with its `csn`), never `CN_ERR_CANCELLED`; the callback never runs on a worker.
- `u_api_interrupt_p1` (`tests/unit/api_engine/interrupt.c`): with checkpoints held, commits fill a 1 MiB log until one waits in P1 for log room; the poll cancels it with `CN_ERR_CANCELLED`, its rows are gone, and once checkpoints run again the next commit succeeds. `cn_commit` and `cn_rollback` pass the connection's poll to the commit task, as statements do.
- `u_api_engine_typed_columns`: every column of a wide batch reads as typed arrays at once, and one refused for its type reads later as the type it has.
- `u_api_bind_text_busy`: a bind from inside a call of its connection is refused as busy, with that message.
- `u_api_copy_source_replaced`: a parameter bound to a host source, then to a value, is that value.
- `u_api_engine_rebind_under_batch`: a batch that outlives its result still reads the large parameter it was made from after a rebind, and a rebind once the batch is gone frees the old value.
- `u_api_engine_arrow_copy_buffers`: empty texts without a data buffer load next to a time column, and so do the smallest int64 of a timestamp and a map of 100,000 entries.
- `u_api_value_writer_many`: `cn_value_writer_scalars` writes a list's items in order and stops at the first refused.
- `u_api_template_errors`: a template whose graph is gone says so when it is prepared, and a name that is not text is refused at each way to add, after which the list still works.
- `f_api_txn_end_full`: with the scheduler full, a rollback and a disconnect end the transaction, and a commit either ends it or leaves it open for the same call to end.
- `f_api_builder_full`: a builder or template call that finds the scheduler full reports it, and a text reported complete runs whole.
- `x_api_scenarios`: one language-neutral scenario file, `tests/bindings/scenarios.txt`, run on the engine by a C runner (`tests/unit/api_engine/scenarios.c`), a Java runner (`ScenarioTest`) and a Python runner (`test_scenarios.py`), each writing a value in the same canonical text: every type, nulls, typed parameters, boundary values (int64 ends, −0.0, NaN, −infinity, a 97-digit decimal, years ±999,999,999, an empty string, list and map), large values, nested data, first and last rows of a batch, partial reads, several open results on one connection, transactions, an abort-only transaction after a failed write, cancel, errors at each step with a syntax error's kind, name and suggestion, a host source loaded by `COPY`, templates added, listed and run, read-only and templates-only restriction, the grammar export, a statement-end event, node labels and properties, and a connection and statement closed before their result, a close twice and a call after close, with the open-handle counts.
- `x_api_ownership`: the test closes the parent first, closes twice, closes from two threads, cancels during a batch and during a large sort, and releases Arrow before and after its stream. The live-handle counts and account bytes are checked after each.
- `u_api_stale_handle`: a statement is closed and another opened so that its slot is reused, and a call with the old handle value gives `CN_ERR_HANDLE_CLOSED`. The last database is closed and another opened so that the runtime and its table are new, and a call with every old handle value gives `CN_ERR_HANDLE_CLOSED`. Random 64-bit values used as handles never succeed. A slot started at 2^40 − 2 retires. A floor at 2^40 − 3 gives `CN_ERR_ID_SPACE` after the second restart. Reusing the oldest freed slot first keeps the highest generation within the table size of the mean.
- `u_api_handle_threads`: four threads each connect, cancel, and close the connection twice, 2,000 times. Every call returns `CN_OK` and no handle is left open.
- `u_api_cancel_race`: a thread cancels without pause while 200,000 calls begin and end. Each cancel lands in a running call or nowhere, and every call ends with the cancel bit clear.
- `u_api_conn_calls` covers the interrupt settings (a zero period with a poll is `CN_ERR_ARGUMENT`, and a change during a call is `CN_ERR_BUSY_CONNECTION`), restriction modes that accumulate, with templates-only implying read-only, idle progress, and the argument and closed-handle refusals of the connection calls.
- `u_api_runtime_life`: two opens share one runtime. A later open that asks for another `(L, N, scope)` is `CN_ERR_RUNTIME_MISMATCH`. When the engine refuses a later open, the others stay untouched and the call reports the engine's error with phase open and its position.
- `u_api_open_missing_dir`: a database in a directory that does not exist is `CN_ERR_IO` saying so, and no directory is made.
- `u_api_cancel_scope`: a cancel between calls does nothing; a cancel racing the end of call k never cancels call k + 1 (200 threaded repeats, `call_seq` started near 2^31).
- `u_api_error_copy`: under UBSan, every accessor is exact for an API refusal and for an engine error with a diagnostic name and suggestions.
- `u_api_open_flags`: each pair of refused flags and scope; `ACCEPT_LOG_LOSS` with a wrong block drops nothing, and with the right block drops a batch once; `CN_LIMIT_PROCESS` with no cap in place is `CN_ERR_UNSUPPORTED`; an empty non-null `temp_dir` is `CN_ERR_ARGUMENT`.
- `u_api_busy_default` (`tests/unit/api_engine/busy.c`): with a zero-initialized options struct, writes go through a checkpoint with 10,000 dirty pages without `CN_ERR_BUSY`. The load is 110 transactions of 500 nodes with a 900-byte string each, whose logged bytes pass five times the 8 MiB log.
- `u_api_two_copies`: a child process stands in for a second copy of the library in one process by making the engine's process mark before its first open. That open fails with `CN_ERR_RUNTIME_MISMATCH` and leaves no runtime, and the next open is refused the same way. A child runs the test because the mark is held until the process ends.
- `u_api_mark_released`: the process mark exists while a database is open. After the last close ends the runtime it is gone, so a copy of the library loaded later opens like a first copy.
- `u_api_callback_misuse`: each entry point called from a provider, an allocator, a poll and a registered function returns `CN_ERR_MISUSE` and the outer statement finishes.
- `u_api_bind_source_lifetime`: a source bound to a `COPY` parameter, rebound, and the statement closed without a run: no callback is called and the database closes with nothing open.
- `u_api_bind_sink_lifetime`: a sink bound to a parameter and the statement closed without a run: no callback is called and the database closes with nothing open.
- `u_api_copy_host_source`: nodes from a bound source and relationships from a list holding a bound source, served 7 bytes per read, load as from files; a source that fails after 10 bytes fails the `COPY` with its own status and loads nothing.
- `u_api_bind_misuse`: a null or closed handle, a null source, sink or callback, a null or empty name, a name the statement does not have and a closed statement are refused; a value bind on a host-bound name is accepted.
- `u_api_bind_source` (`tests/unit/api_engine/provider.c`): a load of two node sources and one relationship source from host callbacks; a failing source; every callback on the calling thread. A sink seeing `finish(0)` after a late error is in `u_api_export_failures` (19-import-export.md).
- `u_api_one_result`: a second `cn_execute` with a result open is `CN_ERR_MISUSE`; a bind during a result changes only the next execution.
- `u_api_health_halted`: a halt of the database file, as a failed background tree edit leaves it, is in `cn_db_health` before any commit; a write then ends with the halt's status, reads go on, the close ends, and the reopened database has what was committed and takes writes.
- `u_api_health` (`tests/unit/api_engine/health.c`): a page spoiled on disk fails a scan with `CN_ERR_CORRUPT_PAGE`, which records it; the next read-write open reports `corruption_page`, its background check ends `PROBLEMS` with at least one problem; with the page's bytes put back, the next open's check ends `CLEAN`, and the open after that reports no record.
- `u_api_deferred_close` and `u_api_close_releases_file` verify that closing the database releases child handles and the file. Releasing a stale child again succeeds.
- `u_api_engine_file_limit_message`: creates under a 24 MiB `max_file_bytes` end with `CN_ERR_DISK_FULL` and a message naming the limit; the committed nodes stay.
- `u_api_create_file_limit` (`unit_api_sim`): a creation with an 8 MiB log under a 1 MiB `max_file_bytes`, and with the smallest log under a limit at the log run's end, fails with `CN_ERR_DISK_FULL` without resizing the file; around the smallest limit at which creation succeeds, found by bisection, no resize of the database file passes the limit, one page below fails with `CN_ERR_DISK_FULL`, and the limit and one page above succeed.
- `f_api_open_sweep`, `f_api_call_sweep` (`tests/unit/api_sim/sweep.c`, `unit_api_sim`: the api and every library under it that reaches the OS built on `os_sim`): for each class of OS call and each position in it, one failed call inside the first `cn_open`, a later `cn_open`, `cn_connect`, `cn_prepare`, `cn_execute` and `cn_result_next` of a write statement; a failed call leaves the open files and directories as it found them, a failed first open also the committed memory, the threads and the process marker; the call then succeeds, after a halt once the database is opened again; every run ends with no file, directory, thread or memory held. `cn_connect` and `cn_result_next` of a spooled result call no OS: their faults come from the failure points of mem and sch (`MEM_TEST_FAULTS`, `SCH_TEST_FAULTS`), swept as two more classes in the simulator build.
- `x_api_cycles` (`tests/unit/api_engine/cycles.c`): 100,000 open, fail, read, close cycles with two threads (50,000 each, with `CN_API_CYCLES_FULL` set; the default run does 1,000 each); no leak (accounts, OS handles, process private bytes flat from cycle 100 to the last), no crash, and neither thread's open waits on the other's.
- `u_api_struct_size`: older and newer sizes of every input and output struct; unknown flags; a nonzero unknown tail is `CN_ERR_MISUSE` naming the field.
- `u_api_exports` (`tests/harness/api_exports.cmake`): the engine library (`constellation.dll` from `tests/harness/adapters/constellation.def`) exports exactly the functions `constellation.h` and `constellation_arrow.h` declare `CN_API`, read from its import library on Windows and from its dynamic symbols elsewhere.
- `u_mem_image_budget` (`tests/harness/image_budget.cmake`): the image the shared library and the CLI map, read from their own section tables (PE) or program headers (ELF) and rounded up to 64 KiB, fits in `CN_IMAGE_BYTES` (01-memory.md); release builds only.
- `u_api_engine_image_charge`: at 100 MiB with one worker and `CN_OPEN_COMMIT_ARENA`, `cn_memory_stats` reports the image charge, and arena, stack and image together stay within the limit.
- `u_api_header_c11_cxx17`: the public headers compile as C11 with `-pedantic` and as C++17; `static_assert` on 48, 64 and 792 bytes and the layout of every public struct.
- `f_api_commit_unknown`, `f_api_commit_unknown_gql`, `f_api_commit_unknown_autocommit`: through `cn_commit`, a GQL `INSERT … COMMIT` (GQLSTATUS 40003) and an autocommit `CREATE`, the token in the error resolves after reopen in both outcomes: a log write refused before any byte reaches the file (fault switch) is not committed, a log sync that fails after the write (fault switch) is committed, and the node of the transaction is there exactly when it committed; the message never says the transaction rolled back.
- `u_api_engine_execute_table_full`, `u_api_engine_next_table_full` (`tests/unit/api_engine/table_full.c`): with the handle table filled by aliases of the open database, `cn_execute` of a write, with and without rows, is `CN_ERR_BUSY` and writes nothing, and after a slot is freed one retry writes exactly once across a reopen; `cn_result_next` before the first and before a middle batch is `CN_ERR_BUSY`, and the retries give the same ordered rows and end as a run with free slots.
- `u_api_register`: a scalar function reading its list argument through `cn_fn_arg_reader`, and one called from openCypher and by its IRI from SPARQL; a fixed-state aggregate over 2,000,000 rows in 1,000,000 groups at a 32 MiB limit, which spills and equals `sum`, and over no rows; a collecting aggregate over one 45 MB group at that limit with a null item, and one over argument pairs; a table function and a table procedure with the TCK's argument-matching rule; the scalar, both aggregate kinds and both table forms again from GQL. SPARQL calls both aggregate kinds by their IRIs, grouped and with DISTINCT; Gremlin reaches the table function and the table procedure through call(). GraphQL has no call form.
- `u_api_snapshot_expiry` checks the next fetch of a streaming read and the next execution in an explicit read-only transaction after the snapshot age limit. An expired read-write transaction refuses execution and rolls back on commit.
- `u_api_call_errors` checks invalid flags, output buffers, parameter and column bounds, a premature summary, a misplaced reader skip, repeated close and use after close from reader to connection.
- `u_api_register_property` registers vertex and edge properties, rejects a truncated identity, and reads the key, owner and value after releasing the source batches.
- `u_api_register_refusals`: each refused aggregate definition is `CN_ERR_ARGUMENT` (no def, a collecting state, a fixed state of 0 or 4,097 bytes, no merge, no finalize, an unknown flag, a `VOID` result, a name taken), a signature without a result is `CN_ERR_SYNTAX`; `cn_fn_result_append` and `cn_fn_result_writer` in a step are `CN_ERR_MISUSE`; a step's `cn_fn_error` fails the statement with its code and message.
- `u_api_provider_thread` (`tests/unit/api_engine/provider.c`): an Arrow source stream, a bound source, and a bound sink taking an export of 200,000 rows in several slabs record their thread ids. The id is always that of the calling host thread.
- `u_api_restrict`: a restricted connection refuses writes, `cn_begin` without `CN_TXN_READ_ONLY`, and, under `CN_CONN_TEMPLATES_ONLY`, `cn_prepare`, each with `CN_ERR_NOT_ALLOWED` and no change; a template runs with typed parameters; no call lifts a restriction; a `COPY` from a readable file under `CN_FS_ALL` on a restricted connection is `CN_ERR_NOT_ALLOWED`; `PROFILE` of a write is refused; restrict after a write in an open transaction is `CN_ERR_MISUSE`.
- `u_api_events`: each event kind appears with its counters; with no reader, a slow reader and a full ring, plans, results and engine accounts are identical and `lost` counts every overwritten slot; no event holds statement text, a value or a path; two emitters a ring apart never produce a torn read, concurrent readers never get one event twice, and `lost` is exact with the ring head started near 2^64.
- `u_api_engine_writer_deep`: lists nested 20,000 deep through the value writer bind, in under 10 seconds under `b_api_engine`, and read back with every level.
- `b_api_engine` (with `-DCN_BENCH=ON`): `unit_api_engine` with its elapsed-time bounds checked: the deep statements and lists, the cancels that land within a second, `MINUS` in merge time and the deep value writer.
- `u_api_engine_min_grant_runs`: a few slabs above the smallest limit at one worker, a `DETACH DELETE` queued behind a running count is served with `G_MIN` once the count is cancelled, and runs its scan below the `Eager` cut.
- `u_api_engine_held_results_busy`: one thread keeps results open at 64 MiB until the next statement cannot be served although all of them are parked: it returns `CN_ERR_BUSY` at a 200 ms busy timeout, and after half of the results close the next statement runs.
- `u_api_engine_prepare_beside_sort`: a sort whose result stays open after its first batch holds the memory of a 64 MiB limit; `RETURN 1` on another connection prepares and runs.
- `u_api_engine_prepare_behind_queue`: while a statement waits in the admission queue behind one that runs, a prepare on another connection waits behind it and both run once the holder ends.
- `u_api_engine_own_cursors_busy`: at the smallest limit and without a busy timeout, one connection opens cursors until one gets `CN_ERR_BUSY`: at least 3 stay open, or 1 while the host holds a batch of each; every cursor then gives all its rows.
- `u_api_engine_two_parked_cursors`: two cursors on two threads at a limit where one is granted everything, without a busy timeout: both are open, then both read to their ends at the same time, and each gives all its rows.
- `u_api_engine_park_races`: one thread reads cursors to their end or closes them after three batches while another runs statements that need their memory: every cursor gives its rows in order and every statement its answer.
- `u_api_engine_events_grant_wait`: a statement waits behind one that runs with all of the statement memory: once that one ends, the queued statement runs and the ring holds one `GRANT_WAIT` with outcome 0 and its bytes asked and given.
- `u_api_engine_events_spill`: a sort of 400,000 rows at a 32 MiB limit gives one `SPILL` before its `STMT_END`, with the same execution id, its bytes in RAM and its grant bytes; a sort of 10 rows gives none; the big sort's `STMT_END` counts its temp bytes written.
- `u_api_engine_events_checkpoint`: writes past a 256 KiB log give `CHECKPOINT` events at C1 start and at the end with the pages written; after a reopen, a statement reading the nodes counts pages read and no temp bytes in its `STMT_END`.
- `u_api_fork_open` (POSIX, `tests/unit/api/open.c`): a child forked before the first open, or after the last close, opens and closes a database of its own; one forked while another thread is inside the first open, or while a database is open, gets `CN_ERR_FORKED` from `cn_open` and does not wait.
- `u_api_fork` (`tests/unit/api_sim/fork.c`, on `os_sim`, whose process id changes as a fork's does): in the child, `cn_open`, `cn_connect`, `cn_prepare`, `cn_execute`, `cn_begin`, `cn_db_health`, `cn_stmt_close`, `cn_disconnect` and `cn_close` return `CN_ERR_FORKED` and touch nothing, an open Arrow stream gives `EIO`, and the stream, its schema and its array are released without effect. Back in the parent, the same handles run the statement and close, and the stream reads on.
- `u_api_in_memory` (`tests/unit/api_engine/in_memory.c`): opening with a null path, an empty path and `:memory:` gives three separate databases. A graph 10 times `L` (360,000 nodes of about 900 bytes) is loaded and queried at 32 MiB through the temp file. The database fails cleanly with `CN_ERR_TEMP_FULL` at `temp_max_bytes` and stays usable. At that point `temp_bytes` is within `temp_max_bytes` and includes the file. No sync call is issued (the OS call counters). After close no file remains, and the directory left by a simulated crash (an owner record with no opener and a file) is gone after the next in-memory open. Cleanup requires the exact `cn-` name with two 32-digit hexadecimal identifiers and an exclusively lockable owner file. `f_mem_process_cap` (22-cli.md) checks that `os_process_memory` stays within `L` under the process cap: its CLI holds a process cap and opens an in-memory database of 1.5 times its 64 MiB.
- `z_api_calls`: a fuzzer issues random sequences of calls on small graphs, with fault injection, and compares the results with the reference model.
- Not covered by a test: a `cn_cancel` that retries its compare-and-swap in a loop instead of trying once. The loop can re-read the word after call k has ended and call k + 1 has begun, and so cancel call k + 1. That window lies between two instructions of the caller and no scheduler point sits there.
- `u_api_check_clean`: the full check reports no problem row on an empty database, after `CREATE`, `SET` and `DELETE`, and after a reopen.
- `u_api_check_indexes`: indexes are declared over nodes that are updated, removed and deleted. The full check finds every index entry, and the statistics agree with the data.
- `u_api_check_misuse`: null handles and output, an unknown level and a closed connection are refused.
- `u_api_check_finding`: after a reopen, a procedure that the test registers through the test hook `api_db_funcs` writes a node count statistic one above the number of nodes of its label. `CN_CHECK_PAGES` reports nothing, and `CN_CHECK_FULL` reports one row `(error, stat, null, KS_STATDELTA, detail)` naming the statistic.
- `u_api_check_restricted`: a read-only connection may run the check. A templates-only connection may not, because `cn_prepare` refuses it.
- `u_api_check_large_value`: a node holds a 3,000-byte string, stored as a large value. Both check levels report nothing before the close and after a reopen, and the string still reads.
- `u_api_engine_copy_term_refused`: a `COPY` from an Arrow column holding an RDF blank node, then one from a column holding an RDF literal, fails with `CN_ERR_TYPE_UNREPRESENTABLE`, takes the stream and loads nothing.
- `u_api_engine_element_busy`: a node read from a batch of a read-write transaction cannot be opened with `cn_element_open` while a `COPY` runs on the same connection (`CN_ERR_BUSY_CONNECTION`). Once the `COPY` ends, the open succeeds.
- `u_api_engine_arrow_source_rebind`: an Arrow source bound once feeds one execution of its `COPY`; a second execution without a new bind is `CN_ERR_ARGUMENT`, and the first load stays.
- `u_api_engine_arrow_copy_long_decimal`: a `COPY` from an Arrow decimal text column whose cell holds 3,000 digits stores the whole decimal, equal to the same decimal bound as a parameter.
- `u_api_check_after_copy`: after a `COPY` from a granted file, both check levels find nothing wrong with the loaded nodes.
- `u_api_copy_reject`: a `COPY` with reject options writes each rejected record to the reject file and counts the rejected rows.
- `u_api_bind_struct_size` checks the `struct_size` of the callbacks: a value below 4 is an argument error, a nonzero byte past the known fields is a misuse, and a shorter struct leaves the fields it lacks unset.
- `u_api_e2e_readers_one_writer` (`tests/unit/api_engine/e2e_snapshots.c`): four read-only transactions read `min`, `max` and `count` of 1,000 nodes while another connection commits 200 transactions that each set all of them to one number: every read sees one number for all 1,000 nodes, never older than that reader's previous read.
- `u_api_e2e_snapshot_repeatable`: inside a read-only transaction, another connection's commits of a `SET` and of a new node stay unseen until the transaction ends, and are visible after it.
- `u_api_e2e_write_conflict`: two transactions begun from the same snapshot write the same node. The second gets `CN_ERR_CONFLICT` at its write or at its commit, and the first one's value stays.
- `u_api_e2e_crash_commits` (`tests/unit/api_engine/e2e_crash.c`): a child process commits one node per statement and ends without a close, after commit 20 to 24 or from a second thread 35 to 63 ms after commit 5; on reopen every acknowledged commit is there with at most one more, the nodes run unbroken from 1, the full check reports no row, and a new write reads back.
- `u_api_e2e_search_smallest_limit` (`tests/unit/api_engine/e2e_small.c`): full-text and vector searches, exact and approximate, of up to 9,000 hits, each joined with two more patterns and sorted in one statement, give at the smallest limit `cn_open` accepts, at 1 and 4 workers, their rows at 256 MiB.
- `u_api_e2e_smallest_limit` (`tests/unit/api_engine/e2e_small.c`): one workload of writes, sorts, grouping, `OPTIONAL MATCH`, `MERGE`, a subquery, deletes, index builds, constraints, graph creation and removal, SPARQL and Gremlin, run at the smallest limit `cn_open` accepts with a 16 MiB temp cap and at 256 MiB with the default temp limit, at 1 and 4 workers: every statement succeeds on both with the same rows, and the known answers match.
- `u_api_e2e_wide_deep_values` (`tests/unit/api_engine/e2e_values.c`): a 50,000-byte string, a list of 20,000 integers, a list 200 levels deep, a map of 50 keys and a map holding the long list and string, each stored on 50 nodes, come back unchanged through scan, sort, a join, `collect` and `UNWIND`, and `SET`; `DISTINCT` and grouping give the right rows for the deep list and the 50-key map and refuse the three values whose key passes 32,000 bytes with `CN_ERR_UNSUPPORTED` (10-operators.md, long keys); after a delete of half the nodes and a reopen the other half read back the same.
- `u_api_e2e_cross_language` (`tests/unit/api_engine/e2e_languages.c`): nodes and relationships written by openCypher, Gremlin and GraphQL are read by the other two, a delete is seen by all three, and SPARQL's quads stay out of the property graph's node and relationship counts.
- `u_api_graphql_operation`: one GraphQL statement over two named queries and a mutation: its parameters are the variables of both queries, each once; no name and an unknown name fail at the execute; each name set in turn runs its operation with the values bound once; an openCypher statement, an unknown option, a null text and a closed statement are refused.
- `u_api_e2e_graphql_long_cursor`: GraphQL pages of one item, each resumed with `after` from the last `_cursor`, over names of 1, 40,000 and 40,001 bytes, two of them equal and one differing only in its last byte, ascending and descending: the pages give the order of one sorted request.
- `u_api_e2e_sparql_bnode_strings`: SPARQL `BNODE(string)` gives one blank node per distinct simple literal within a solution, the same for two expressions and inside an `OPTIONAL`'s `FILTER`; solutions get nodes of their own, and the integer 1 gives none.
- `u_api_reader_across_checkpoints`: a read-only transaction keeps its answer across commits and checkpoints, and `cn_memory_stats` gives its age.
- `u_api_e2e_crash_indexes`: a process killed after writing under a range, a unique and a full-text index: after the recovery each index answers and refuses as before, and the check finds nothing.
- `u_api_e2e_limit_sweep`: one workload at growing memory limits from the smallest gives the same rows at each.
- `u_api_e2e_long_reader_reported`: `cn_memory_stats` names the oldest reader's age and the bytes it kept, and the oldest writer's age.
- `u_api_bind_invalid_utf8`: invalid UTF-8 bound inline, bound as a large value, or returned by a host function is refused and nothing is stored.
- `u_api_engine_reuse_after_reader`: nodes rewritten past the delta's cap while a reader holds the first version: it reads its rows, and once it ends the file stops growing.
- `u_api_engine_summary_changes`: the counts of created, set, labelled and deleted elements in the summary of each kind of write.
- `u_api_engine_rerun_fresh`: a prepared statement run again reads its new `SKIP` parameter, a new random value and a new clock.
- `u_api_database_write_lock`: another handle cannot write to the root slots or the log of an open database, which goes on and reopens.
- `u_api_open_waits_for_scanner`: a file another program holds open is `CN_ERR_LOCKED` with the path in the message after the busy timeout, and opens once that program lets go within it.
- `u_api_engine_open_keeps_format`: a reopen leaves the format fields of both root slots as they were.
- `u_api_in_memory_cwd`: an in-memory database leaves no file in the working directory.
- `u_api_temp_cap_floor`: a `temp_max_bytes` under the minimum is refused with the minimum in the message, and four results stay open at that minimum.
- `u_api_engine_large_list_literal`: a list of 2,000,000 literals is prepared in pieces and run within the memory limit.
- `u_api_engine_limit_returns`: 20 statements that need more than the smallest limit and 100 rolled back writes each leave the statement memory where it was.
- `u_api_packed_string_filter`: an equality filter on a string column of packed blocks counts what was loaded.
- `u_api_readonly_dir`: a read-only open of a database whose directory denies new directories opens and reads.
- `u_api_unicode_paths`: database and temp directories with accents and symbols in their names.
- `u_api_open_unicode_paths`: a database path of more than 300 bytes opens and opens again.
- `f_api_spill_sweep`: two statements that spill at the smallest limit, with a fault at each OS call of their execution and of their rows: each fault ends in its error, and the database goes on.
- `x_api_engine_string_4g`: a string result just over 4 GiB keeps its length in every language that creates it.

## Lessons applied

13 and 37 (handles with lifetimes, per-call errors, use-after-close tests), 6 (`CN_COMMIT_UNKNOWN`).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X26 bindings | Zero crashes, leaks or wrong owners in `x_api_cycles` on Java 11, Java 19 and Python 3.11 | — |
| X26 typed column fast paths | Keep `cn_batch_column_*` only if a Python or Java scan is at least 2x faster with them | Offered for int64, double, bool |
