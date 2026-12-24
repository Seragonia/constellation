/* Constellation, an embedded graph database: the public C interface. Compiles as C11 and C++17. */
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
#define CN_ERR_UNSUPPORTED_DEVICE 107u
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

/* Handles: 64-bit values, not pointers. Zero is never a valid handle. */
typedef struct cn_db {
    uint64_t v;
} cn_db;
typedef struct cn_conn {
    uint64_t v;
} cn_conn;
typedef struct cn_stmt {
    uint64_t v;
} cn_stmt;
typedef struct cn_stmt_builder {
    uint64_t v;
} cn_stmt_builder;
typedef struct cn_result {
    uint64_t v;
} cn_result;
typedef struct cn_batch {
    uint64_t v;
} cn_batch;
typedef struct cn_lob {
    uint64_t v;
} cn_lob;
typedef struct cn_value_reader {
    uint64_t v;
} cn_value_reader;
typedef struct cn_value_writer {
    uint64_t v;
} cn_value_writer;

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

typedef struct cn_error {
    uint64_t opaque[99];
} cn_error; /* 792 bytes of caller memory */
CN_API uint32_t cn_error_code(const cn_error *);
CN_API uint32_t cn_error_detail(const cn_error *);
CN_API uint32_t cn_error_phase(const cn_error *);
CN_API uint64_t
cn_error_position(const cn_error *); /* statement byte offset; log block of a refused open; else UINT64_MAX */
CN_API int64_t cn_error_os(const cn_error *);
CN_API const char *cn_error_message(const cn_error *);       /* NUL-terminated UTF-8 inside the cn_error */
CN_API const char *cn_error_language_code(const cn_error *); /* TCK detail, GQLSTATUS, SQLSTATE or "" */
CN_API uint32_t cn_error_retryable(const cn_error *);
CN_API cn_status cn_error_token(const cn_error *, uint8_t token[32]);                   /* after CN_COMMIT_UNKNOWN */
CN_API uint32_t cn_error_kind(const cn_error *);                                        /* CN_DIAG_* or 0 */
CN_API cn_status cn_error_name(const cn_error *, char *buf, uint32_t cap, uint32_t *n); /* at most 64 bytes */
CN_API cn_status cn_error_suggestion(const cn_error *, uint32_t index, char *buf, uint32_t cap,
                                     uint32_t *n); /* CN_EOF past the last */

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
#define CN_FS_READ         1u
#define CN_FS_WRITE        2u

#define CN_DURABLE 0u
#define CN_NO_SYNC 1u /* tests only */

typedef struct cn_open_options {
    uint32_t struct_size;
    uint32_t flags;        /* CN_OPEN_* */
    uint64_t memory_limit; /* 0 = 1/4 of physical RAM, at least the minimum */
    uint32_t threads;      /* 0 = physical cores; at most 64 */
    uint32_t limit_scope;  /* CN_LIMIT_* */
    const char *temp_dir;  /* null = automatic temp directory */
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
    cn_status halted;     /* CN_OK, or the status that halted writes */
    uint32_t check_state; /* CN_HEALTH_CHECK_* of the background check */
    uint32_t pad;
    uint64_t check_problems;
    uint64_t corruption_page; /* 0 = none recorded */
};
CN_API cn_status cn_db_health(cn_db, struct cn_db_health *out);

CN_API cn_status cn_db_open_handles(cn_db, uint32_t *counts, uint32_t cap); /* indexed by CN_KIND_* */

struct cn_memory_stats {
    uint32_t struct_size;
    uint32_t scope; /* CN_LIMIT_* in force */
    uint64_t limit, arena_bytes, arena_committed, engine_peak, image_bytes, stack_bytes;
    uint64_t cache_bytes, result_bytes, statement_bytes, reserve_bytes;
    uint64_t commit_failures, admissions_waiting;
    uint64_t process_private_bytes, process_peak_bytes;
    uint64_t temp_bytes, temp_max_bytes;
    uint64_t oldest_view_age_ms, oldest_view_held_bytes, oldest_txn_age_ms, durable_pins;
    uint32_t creation_unverified;
};
CN_API cn_status cn_memory_stats(cn_db, struct cn_memory_stats *out);

CN_API cn_status cn_fs_grant(cn_db, const char *dir, uint64_t len, uint32_t rights,
                             cn_error *); /* CN_FS_READ | CN_FS_WRITE */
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
CN_API cn_status cn_events_read(cn_db, cn_event *out, uint32_t cap, uint32_t *n,
                                uint64_t *lost); /* any thread; never blocks */

/* Templates */
CN_API cn_status cn_template_add(cn_db, const char *name, uint64_t name_len, uint32_t lang, const char *text,
                                 uint64_t len, cn_error *); /* read-only statements; a used name is CN_ERR_ARGUMENT */
/* The same template in pieces: begin, append each piece in order, end; end always frees the builder. */
CN_API cn_status cn_template_add_begin(cn_db, const char *name, uint64_t name_len, uint32_t lang, cn_stmt_builder *out,
                                       cn_error *);
CN_API cn_status cn_template_add_append(cn_stmt_builder, const char *text, uint64_t len, cn_error *);
CN_API cn_status cn_template_add_end(cn_stmt_builder, cn_error *);

/* Connections */
#define CN_CONN_READ_ONLY      1u
#define CN_CONN_TEMPLATES_ONLY 2u /* implies CN_CONN_READ_ONLY */
typedef uint32_t (*cn_poll_fn)(void *ctx);

CN_API cn_status cn_connect(cn_db, cn_conn *out, cn_error *);
CN_API cn_status cn_disconnect(cn_conn);
CN_API cn_status cn_cancel(cn_conn); /* any thread; never blocks; the call running now only */
CN_API cn_status cn_conn_set_interrupt(cn_conn, uint32_t period_ms, cn_poll_fn poll,
                                       void *ctx);         /* host thread; nonzero cancels */
CN_API cn_status cn_conn_restrict(cn_conn, uint32_t mode); /* accumulates; never lifted */

#define CN_PROGRESS_IDLE         0u
#define CN_PROGRESS_COMPILING    1u
#define CN_PROGRESS_RUNNING      2u
#define CN_PROGRESS_WAITING_HOST 3u
#define CN_PROGRESS_COMMITTING   4u
struct cn_progress {
    uint32_t struct_size;
    uint32_t state; /* CN_PROGRESS_* */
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
#define CN_EXPLAIN         1u
#define CN_PROFILE         2u

CN_API cn_status cn_prepare(cn_conn, uint32_t lang, const char *text, uint64_t len, uint32_t flags, cn_stmt *out,
                            cn_error *);
CN_API cn_status cn_prepare_begin(cn_conn, uint32_t lang, uint32_t flags, cn_stmt_builder *out, cn_error *);
CN_API cn_status cn_prepare_append(cn_stmt_builder, const char *text, uint64_t len, cn_error *);
CN_API cn_status cn_prepare_end(cn_stmt_builder, cn_stmt *out, cn_error *); /* frees the builder in every case */
/* Frees a builder of a statement or a template that was not ended; idempotent. A builder holds its connection or
 * database, and so the file, open until it is ended or aborted. */
CN_API cn_status cn_stmt_builder_abort(cn_stmt_builder);
CN_API cn_status cn_template_prepare(cn_conn, const char *name, uint64_t name_len, cn_stmt *out, cn_error *);
CN_API cn_status cn_stmt_param_count(cn_stmt, uint32_t *n);
CN_API cn_status cn_stmt_param_name(cn_stmt, uint32_t index, uint64_t offset, char *buf, uint32_t cap, uint32_t *n,
                                    uint64_t *len);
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

#define CN_RDF_IRI      1u
#define CN_RDF_BLANK    2u
#define CN_RDF_LITERAL  3u
#define CN_RDF_DIR_NONE 0u
#define CN_RDF_DIR_LTR  1u
#define CN_RDF_DIR_RTL  2u

#define CN_VEC_F16 1u
#define CN_VEC_F32 2u
#define CN_VEC_F64 3u
#define CN_VEC_I8  4u

/* Pointers are borrowed: from cn_batch_value until the batch is released; from cn_value_reader_next until the next call
 * on the reader; into cn_bind_value only for the call. */
typedef struct cn_value {
    uint32_t type;  /* CN_TYPE_* */
    uint32_t flags; /* CN_VALUE_LARGE */
    union {
        uint8_t boolean;
        int64_t i64;
        double f64;
        struct {
            const uint8_t *ptr;
            uint64_t len;
        } bytes; /* string (UTF-8), bytes; LARGE: len only */
        struct {
            const char *digits;
            uint64_t digits_len;
            int64_t scale;
            uint8_t negative;
            uint8_t pad[7];
        } decimal;
        struct {
            int64_t days;
            int64_t nanos;
            int32_t offset_seconds;
            uint32_t zone_len;
            const char *zone;
        } temporal;
        struct {
            int64_t months, days, seconds;
            int32_t nanos;
            uint32_t pad;
        } duration;
        uint8_t uuid[16];
        struct {
            uint32_t element;
            uint32_t dim;
            const void *data;
        } vector; /* CN_VEC_*, little-endian elements */
        struct {
            uint64_t graph, id;
        } node;
        struct {
            uint64_t graph, id, start, end;
        } relationship;
        struct {
            uint64_t count;
        } container; /* path steps, list, set, map items */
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
/* The text of a scalar that is not LARGE, from byte position on; *done is 1 once the last byte is out. */
CN_API cn_status cn_value_text(const cn_value *, uint32_t style, uint64_t offset, char *buf, uint32_t cap, uint32_t *n,
                               uint8_t *done);

/* Parameters are copied when bound. A bind while a result is open affects only the next execution. */
CN_API cn_status cn_bind_value(cn_stmt, const char *name, uint64_t name_len, const cn_value *value);
CN_API cn_status cn_bind_text(cn_stmt, const char *name, uint64_t name_len, uint32_t type, const char *text,
                              uint64_t len, cn_error *); /* parsed by the engine as that CN_TYPE_*, never guessed */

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
CN_API cn_status cn_value_writer_scalars(cn_value_writer, const cn_value *values,
                                         uint32_t n); /* each in order, up to the first refused */
CN_API cn_status cn_value_writer_bytes(cn_value_writer, const void *bytes,
                                       uint32_t n); /* continues a string, bytes or key */
CN_API cn_status cn_value_writer_begin(cn_value_writer, cn_value_event container); /* LIST_BEGIN, MAP_BEGIN, MAP_KEY */
CN_API cn_status cn_value_writer_end(cn_value_writer);   /* container, key, or the whole value: then bound and closed */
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
/* COPY ... FROM $name and COPY ... TO $name. The callbacks run on the host thread inside cn_execute or cn_result_next
 * of the statement, and must not call the API (CN_ERR_MISUSE). */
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
CN_API cn_status cn_result_column_name(cn_result, uint32_t index, uint64_t offset, char *buf, uint32_t cap,
                                       uint32_t *n);
CN_API cn_status cn_result_next(cn_result, cn_batch *out, cn_error *); /* CN_EOF at the end */
CN_API cn_status cn_result_summary(cn_result, cn_summary *out);        /* after CN_EOF */
CN_API cn_status cn_result_close(cn_result);

#define CN_CHECK_PAGES 1u
#define CN_CHECK_FULL  2u
CN_API cn_status cn_check(cn_conn, uint32_t level, cn_result *report,
                          cn_error *); /* rows (severity, kind, page, keyspace, detail) */
CN_API cn_status cn_grammar_export(cn_conn, uint32_t lang, cn_result *out, cn_error *); /* rows (kind, name, text) */
CN_API cn_status cn_template_list(cn_conn, cn_result *out, cn_error *); /* rows (name, language, text) */

/* Batches */
CN_API cn_status cn_batch_rows(cn_batch, uint32_t *n);
CN_API cn_status cn_batch_value(cn_batch, uint32_t col, uint32_t row,
                                cn_value *out); /* containers: type and count only */
CN_API cn_status cn_batch_column_int64(cn_batch, uint32_t col, const int64_t **data,
                                       const uint8_t **valid); /* one byte per row */
CN_API cn_status cn_batch_column_double(cn_batch, uint32_t col, const double **data, const uint8_t **valid);
CN_API cn_status cn_batch_column_bool(cn_batch, uint32_t col, const uint8_t **data, const uint8_t **valid);
CN_API cn_status cn_batch_release(cn_batch); /* any thread */

CN_API cn_status cn_lob_open(cn_batch, uint32_t col, uint32_t row, cn_lob *out, cn_error *);
CN_API cn_status cn_lob_size(cn_lob, uint64_t *bytes);
CN_API cn_status cn_lob_read(cn_lob, uint64_t offset, void *buf, uint32_t cap, uint32_t *n, cn_error *);
CN_API cn_status cn_lob_close(cn_lob);

CN_API cn_status cn_value_reader_open(cn_batch, uint32_t col, uint32_t row, cn_value_reader *out, cn_error *);
CN_API cn_status cn_value_reader_next(cn_value_reader, cn_value_event *event, cn_value *scalar, cn_error *);
CN_API cn_status cn_value_reader_skip(cn_value_reader);             /* the container just begun */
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

/* Registration of trusted native code. Callbacks run on engine workers and must not block, keep pointers after they
 * return, use more than 16 KiB of stack, or call any function except cn_fn_* on their own context. */
typedef struct cn_fn_ctx cn_fn_ctx; /* valid during one callback */
#define CN_FN_DETERMINISTIC 1u
#define CN_AGG_COLLECTING   2u

CN_API void *cn_fn_user(cn_fn_ctx *);
CN_API cn_status cn_fn_arg_read(cn_fn_ctx *, uint32_t arg, uint64_t offset, void *buf, uint32_t cap,
                                uint32_t *n); /* large args */
CN_API cn_status cn_fn_arg_reader(cn_fn_ctx *, uint32_t arg,
                                  cn_value_reader *out); /* containers; collecting: arg 0 is the group */
CN_API cn_status cn_fn_result_append(cn_fn_ctx *, const void *bytes,
                                     uint32_t n);                        /* string or bytes result of any length */
CN_API cn_status cn_fn_result_writer(cn_fn_ctx *, cn_value_writer *out); /* container result */
CN_API cn_status cn_fn_row(cn_fn_ctx *, const cn_value *cells,
                           uint32_t n); /* table function row; CN_EOF: batch full, return */
CN_API cn_status cn_fn_error(cn_fn_ctx *, cn_status code, const char *message, uint64_t len);

typedef struct cn_function_def {
    uint32_t struct_size;
    uint32_t flags;        /* CN_FN_DETERMINISTIC */
    const char *signature; /* "ns.name(a :: INTEGER, b = 1 :: FLOAT?) :: STRING?" */
    uint64_t signature_len;
    cn_status (*call)(cn_fn_ctx *, const cn_value *args, uint32_t n, cn_value *out);
    void *user;
} cn_function_def;

typedef struct cn_aggregate_def {
    uint32_t struct_size;
    uint32_t flags; /* CN_FN_DETERMINISTIC, CN_AGG_COLLECTING */
    const char *signature;
    uint64_t signature_len;
    uint32_t state_size; /* fixed state: 1 to 4,096 bytes of plain data; collecting: 0 */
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
    const char *signature; /* "ns.name(a :: INTEGER) :: (x :: STRING?, y :: INTEGER)" */
    uint64_t signature_len;
    uint32_t state_size; /* 1 to 4,096 */
    uint32_t pad;
    cn_status (*open)(cn_fn_ctx *, void *state, const cn_value *args, uint32_t n);
    cn_status (*next)(cn_fn_ctx *, void *state, uint32_t *done); /* emits at most one batch with cn_fn_row */
    void (*close)(void *state);
    void *user;
} cn_table_function_def;

typedef struct cn_table_procedure_def {
    uint32_t struct_size;
    uint32_t pad;
    const char *signature; /* no outputs: a VOID procedure */
    uint64_t signature_len;
    const cn_value *cells; /* rows * (inputs + outputs), copied at registration */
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
