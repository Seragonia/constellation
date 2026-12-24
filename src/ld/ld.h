/* Layer 14: the bulk loader. There is one job per COPY … FROM with bulk. The job runs inside the statement that issued
 * it: its operator drives ld_bulk_step turn by turn under the statement's grant and exec context. Nothing of it is
 * visible before its commit. A job runs one task at a time. */
#ifndef CN_LD_H
#define CN_LD_H

#include "base.h"
#include "io.h"

struct exec_ctx;
struct sch_wait_desc;

enum : uint32_t {
    LD_JOB_BYTES = 20000,
};

/* The names and texts of a spec are either short or long. A long one (more than LD_TEXT_SHORT_MAX bytes) is a temp
 * large value of text: its cn_slice contains the length of the text and points at the value's lob_loc. Paths are always
 * short. */
enum : uint32_t { LD_TEXT_SHORT_MAX = 65520 };

enum ld_kind : uint8_t { LD_NODES = 1, LD_RELS = 2, LD_QUADS = 3 };
enum ld_role : uint8_t {
    LD_COL_SKIP = 0,
    LD_COL_PROPERTY,
    LD_COL_KEY,   /* nodes: a key column of the key label; also stored as a property under its name */
    LD_COL_LABEL, /* nodes: label names from data */
    LD_COL_TYPE,  /* relationships: the type from data */
    LD_COL_SRC_KEY,
    LD_COL_DST_KEY,
};
enum ld_duplicate : uint8_t { LD_DUP_ERROR = 0, LD_DUP_FIRST, LD_DUP_LAST };
enum ld_missing : uint8_t { LD_MISSING_ERROR = 0, LD_MISSING_REJECT, LD_MISSING_CREATE };
enum ld_path : uint8_t { LD_PATH_FAST = 1, LD_PATH_APPEND = 2 };

/* Names read one at a time; each is borrowed until the next call. */
struct ld_names {
    uint64_t n;
    cn_status (*get)(void *ctx, uint64_t index, cn_slice *out);
    void *ctx;
};

/* property is the stored name of a LD_COL_PROPERTY or LD_COL_KEY column. Empty means the column's header name. Borrowed
 * until the next call. */
struct ld_column {
    cn_slice property;
    uint8_t role;
    uint8_t pad[7];
};

/* One source. input is opened by the host, or is null with path set; the job opens a path when it reads it. Slices and
 * pointers stay valid until ld_job_close. */
struct ld_source {
    struct io_source *input;
    cn_slice path;
    const struct io_options *options;
    struct ld_names labels; /* LD_NODES: the label set, unless an LD_COL_LABEL column gives it */
    cn_slice key_label;     /* LD_NODES: one of labels, the ID space of its keys; empty: no key */
    cn_slice type;          /* LD_RELS: empty when an LD_COL_TYPE column gives it */
    cn_slice src_label;     /* LD_RELS: key labels of the ends */
    cn_slice dst_label;
    cn_slice rdf_graph; /* LD_QUADS: the graph IRI of a statement without one; empty: the default graph */
    uint64_t n_columns;
    cn_status (*column)(void *ctx, uint64_t index, struct ld_column *out);
    void *column_ctx;
    uint8_t kind;
    uint8_t format;
    uint8_t pad[6];
};

struct ld_spec {
    cn_slice graph; /* the target graph's name */
    uint32_t n_sources;
    cn_status (*source)(void *ctx, uint32_t index, struct ld_source *out);
    void *ctx;
    struct io_sink *reject; /* with IO_ON_ERROR_SKIP or LD_MISSING_REJECT */
    uint64_t reject_limit;
    uint8_t duplicates;
    uint8_t missing;
    uint8_t on_error;
    bool rowwise; /* bulk: false: the rows are written as ordinary versions (the append path) on any graph */
    bool silent;  /* LD_QUADS: a document that cannot be read loads nothing and is no error (SPARQL LOAD SILENT) */
    uint8_t pad[3];
    uint64_t
        batch_rows; /* rowwise: a job stops after this many rows and the next batch goes on (ld_job_next); 0: none */
};

/* The execution context of the issuing statement: its run_ctx (account, temp, pool), its transaction and its lob cache.
 * Borrowed for the job's lifetime. */
struct ld_env {
    struct exec_ctx *exec;
};

/* rows_read = loaded + rejected + duplicates_dropped (invariant 1). */
struct ld_result {
    uint64_t rows_read;
    uint64_t nodes_loaded;
    uint64_t rels_loaded;
    uint64_t quads_loaded;
    uint64_t rows_rejected;
    uint64_t duplicates_dropped;
    uint64_t nodes_created;
    uint8_t path;
    uint8_t pad[7];
};

struct ld_job {
    alignas(8) uint8_t state[LD_JOB_BYTES];
};

/* Reads nothing yet: checks the shape of the spec (CN_ERR_ARGUMENT naming the source) and keeps the pointers. */
cn_status ld_job_open(struct ld_job *job, const struct ld_env *env, const struct ld_spec *spec);
/* One turn of the current stage: a whole pass, or the part of it up to a wait. Returns CN_WAIT with ld_job_wait armed;
 * any other error ends the job with nothing published. done is set after the commit. After a wait, call it again with
 * the same job. */
cn_status ld_bulk_step(struct ld_job *job, bool *done);
struct sch_wait_desc *ld_job_wait(struct ld_job *job);
/* The counts of the job, or of its last batch. */
void ld_job_result(const struct ld_job *job, struct ld_result *out);
/* After done with spec.batch_rows: the batch stopped at batch_rows rows, and there may be more input. The caller
 * commits. ld_job_next then starts the next batch where this one stopped, with the source it was reading still open,
 * and ld_bulk_step runs it. */
bool ld_job_more(const struct ld_job *job);
cn_status ld_job_next(struct ld_job *job);
/* May be called in any state and never fails. The staged owner of an unpublished load is left to the reclaim, and every
 * stream and sorter is dropped. */
void ld_job_close(struct ld_job *job);

/* For tests (u_ld_parallel_past_2_32): while n is not 0, a fast-path load takes, in place of relationship sources, n
 * relationships of type `type` from its node of rank src to its node of rank dst. They come as the sorted runs that the
 * relationship passes read, generated as they are read and never staged in temp. */
struct ld_synthetic {
    uint64_t n, src, dst;
    cn_slice type;
};
extern struct ld_synthetic ld_test_synthetic;

/* Registers the bulk COPY operator. Called by api/modules.c before the workers start. */
cn_status ld_register(void);

#endif
