/* Layer 14: sources, sinks, codecs, decompression history, and the format readers and writers. Runs on engine workers,
 * with one task at a time per object. Host callbacks run on the host thread through the statement's handoff slot. */
#ifndef CN_IO_H
#define CN_IO_H

#include "base.h"
#include "os.h"
#include "tmp.h"

struct exec_ctx;
struct exec_batch;

enum : uint32_t {
    IO_PATH_MAX = 32767,
    IO_SAMPLE_ROWS = 1024,
    IO_ERROR_SAMPLE_BYTES = 80,
    IO_THRIFT_DEPTH_MAX = 64,
    IO_XML_ENTITIES_MAX = 10000,
    IO_XML_DEPTH_MAX = 8,
    IO_XML_EXPANSION_MAX = 16777216,
    IO_PARQUET_PAGE_BYTES = 1048576,
    IO_PARQUET_GROUP_ROWS = 1000000,
    IO_PARQUET_GROUP_BYTES = 134217728,
    IO_HANDLE_BYTES = 1024,
    IO_HIST_BYTES = 256,
    IO_FILE_BYTES = 1024,
};

enum io_format : uint8_t {
    IO_FMT_CSV = 1,
    IO_FMT_TSV,
    IO_FMT_EDGES,
    IO_FMT_JSONL,
    IO_FMT_JSON,
    IO_FMT_PARQUET,
    IO_FMT_NTRIPLES,
    IO_FMT_NQUADS,
    IO_FMT_TURTLE,
    IO_FMT_TRIG,
    IO_FMT_ARROW_C,
    IO_FMT_ARROW_STREAM,
    IO_FMT_ARROW_FILE,
    IO_FMT_GRAPHML,
    IO_FMT_RDFXML,
    IO_FMT_JSONLD,
    IO_FMT_CSV_PAIR, /* written only: a whole graph's nodes and relationships files */
};

/* The numbers of Parquet's CompressionCodec, followed by the codecs of other formats. */
enum io_codec_id : uint8_t {
    IO_CODEC_NONE = 0,
    IO_CODEC_SNAPPY = 1,
    IO_CODEC_GZIP = 2,
    IO_CODEC_LZO = 3,
    IO_CODEC_BROTLI = 4,
    IO_CODEC_LZ4_HADOOP = 5,
    IO_CODEC_ZSTD = 6,
    IO_CODEC_LZ4_RAW = 7,
    IO_CODEC_LZ4_FRAME = 8,
};

enum io_on_error : uint8_t { IO_ON_ERROR_STOP = 0, IO_ON_ERROR_SKIP = 1 };
enum io_text_encoding : uint8_t { IO_ENC_UTF8 = 0, IO_ENC_UTF16LE, IO_ENC_UTF16BE, IO_ENC_LATIN1, IO_ENC_CP1252 };
enum : uint8_t { IO_COL_NOT_NULL = 1u << 0, IO_COL_RAW_BYTES = 1u << 1 };

/* read returns CN_EOF, with *n 0, only at the end. read_at and size are null for streams. close is called once and
 * never fails. ordinal is the place of the source in its statement's list, which errors name when there is no path. */
struct io_source {
    cn_status (*read)(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n);
    cn_status (*read_at)(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n);
    cn_status (*size)(void *ctx, uint64_t *bytes);
    void (*close)(void *ctx);
    void *ctx;
    uint32_t ordinal;
    uint8_t format; /* a host source whose binding fixes its format: that IO_FMT_*; else 0 */
};

/* finish is called exactly once; when commit is false, it discards every byte written. */
struct io_sink {
    cn_status (*write)(void *ctx, const uint8_t *src, uint32_t n);
    cn_status (*finish)(void *ctx, bool commit);
    void *ctx;
};

/* Declared columns, read one at a time; name is borrowed until the next call. tag FMT_TAG_NULL means that the type is
 * sampled. */
struct io_column {
    cn_slice name;
    uint8_t tag;
    uint8_t flags;
    uint8_t pad[6];
};

struct io_schema {
    uint64_t n_columns;
    cn_status (*column)(void *ctx, uint64_t index, struct io_column *out);
    void *ctx;
};

/* Every pointer and slice is borrowed until the reader or writer closes. A code point of 0 means none. */
struct io_options {
    const struct io_schema *schema; /* null: the header or the file's own schema */
    struct io_sink *reject;         /* with IO_ON_ERROR_SKIP: file, row, offset, reason, raw bytes */
    struct base_src null_text;
    struct base_src base_iri;
    uint64_t reject_limit;
    uint64_t xml_expansion_max;
    uint32_t xml_entities_max;
    uint32_t delimiter;
    uint32_t quote;
    uint32_t escape;
    uint32_t comment;
    uint8_t xml_depth_max;
    uint8_t encoding;
    uint8_t on_error;
    uint8_t
        outer_codec; /* text formats: IO_CODEC_NONE, IO_CODEC_GZIP or IO_CODEC_ZSTD; writers: also the Parquet codec */
    bool header;
    bool all_text;
    bool graphml_edges; /* GraphML: the rows are the edges, else the nodes */
};

struct io_counts {
    uint64_t rows_read;
    uint64_t rows_emitted;
    uint64_t rows_rejected;
    uint64_t bytes_read;
};

struct io_file {
    alignas(8) uint8_t state[IO_FILE_BYTES];
};
struct io_seekable {
    alignas(8) uint8_t state[IO_HANDLE_BYTES];
};
struct io_hist {
    alignas(8) uint8_t state[IO_HIST_BYTES];
};
struct io_codec {
    alignas(8) uint8_t state[IO_HANDLE_BYTES];
};
struct io_reader {
    alignas(8) uint8_t state[IO_HANDLE_BYTES];
};
struct io_writer {
    alignas(8) uint8_t state[IO_HANDLE_BYTES];
};

/* Paths which are named by a statement (the protocol described in 23-security.md). file is the file's state, when open.
 * A sink cannot replace a file. */
/* The file-access setting and grant table of one database (23-security.md): file_access is CN_FS_NONE,
 * CN_FS_GRANTED_ONLY or CN_FS_ALL, and rights is CN_FS_READ | CN_FS_WRITE. Host threads grant and revoke while workers
 * open files. */
enum : uint32_t { IO_GRANTS_MAX = 32, IO_GRANT_PATH = 512 };
enum : uint32_t { IO_FS_NONE = 0, IO_FS_GRANTED_ONLY = 1, IO_FS_ALL = 2, IO_FS_READ = 1, IO_FS_WRITE = 2 };
/* The setting for a restricted connection's own statements (20-c-api.md): no file access, CN_ERR_NOT_ALLOWED. */
enum : uint32_t { IO_FS_RESTRICTED = 3 };
struct io_fs {
    os_mutex lock;
    uint32_t file_access;
    uint32_t n_grants;
    os_file_id db_id; /* the open database file: never readable through a statement, whatever name leads to it */
    struct io_grant {
        uint32_t len;
        uint32_t rights;
        char dir[IO_GRANT_PATH];
    } *grants; /* IO_GRANTS_MAX entries, the owner's memory */
};
void io_fs_init(struct io_fs *fs, uint32_t file_access, struct io_grant *grants);
void io_fs_deinit(struct io_fs *fs);
/* Opens dir and stores its canonical path. CN_ERR_ARGUMENT for rights outside read and write, a path of 3,000 bytes or
 * more or a canonical path of IO_GRANT_PATH bytes or more; CN_ERR_MISUSE for a grant past IO_GRANTS_MAX. */
cn_status io_fs_grant(struct io_fs *fs, const char *dir, uint64_t len, uint32_t rights, struct base_error *error);
/* Opens that start after it see no grant. */
void io_fs_revoke_all(struct io_fs *fs);
cn_status io_source_open_path(struct exec_ctx *ctx, cn_slice path, struct io_file *file, struct io_source *out);
cn_status io_sink_open_path(struct exec_ctx *ctx, cn_slice path, struct io_file *file, struct io_sink *out);
/* A COPY path given with no format: CN_ERR_ARGUMENT when its extension, past a .gz or .zst, is that of a format other
 * than CSV, so such a file is neither read nor written as CSV unasked. */
cn_status io_path_format_check(struct exec_ctx *ctx, cn_slice path);

/* out is in itself when it has read_at; otherwise the stream is copied into a TMP_REWINDABLE temp stream, one slab per
 * step, and out reads that. Close in with in->close as usual; io_seekable_close drops the copy. */
cn_status io_seekable_open(struct io_seekable *seekable, struct run_ctx *ctx, struct io_source *source);
cn_status io_seekable_step(struct io_seekable *seekable, bool *done);
void io_seekable_source(struct io_seekable *seekable, struct io_source *out);
void io_seekable_close(struct io_seekable *seekable);

/* Decompression history: a window of 0 keeps the whole output. copy appends n bytes from distance back and also writes
 * them to dst; it gives CN_ERR_IMPORT_CORRUPT for a distance of 0, past the output or past the window. Uses the
 * stream's 2 slabs. */
cn_status io_hist_open(struct io_hist *hist, struct run_ctx *ctx, uint64_t window);
cn_status io_hist_append(struct io_hist *hist, const uint8_t *src, uint32_t n);
cn_status io_hist_copy(struct io_hist *hist, uint64_t distance, uint32_t n, uint8_t *dst);
uint64_t io_hist_length(const struct io_hist *hist);
void io_hist_close(struct io_hist *hist);

/* expect_len is the declared output length, or UINT64_MAX when there is none; it is checked, but never used to allocate
 * memory. in_end marks the last input. done is set when the output has ended and every size and checksum matched. */
bool io_codec_available(uint8_t codec, bool decompress);
cn_status io_codec_open(struct io_codec *handle, struct run_ctx *ctx, uint8_t codec, bool decompress,
                        uint64_t expect_len);
cn_status io_codec_run(struct io_codec *handle, cn_slice input, bool in_end, uint8_t *dst, uint32_t cap,
                       uint32_t *in_used, uint32_t *out_len, bool *done);
void io_codec_close(struct io_codec *handle);

/* Reads text as a value of tag, the way a declared text column is read (FMT_TAG_TRUE for booleans); out may borrow
 * text. CN_ERR_IMPORT_CORRUPT when the text does not fit the type. */
struct val_ref;
cn_status io_text_cast(uint8_t tag, cn_slice text, struct val_ref *out);

/* next completes and returns CN_EOF at end of last row; CN_WAIT with descriptor armed by
 * the exec_ctx's descriptor (host source); error with position. A rejected row under IO_ON_ERROR_SKIP is sent to reject
 * sink and counted. Each row has its input sequence in the batch. schema: valid after open for self-describing formats,
 * or after first next otherwise. */
cn_status io_reader_open(struct io_reader *reader, struct exec_ctx *ctx, uint8_t format,
                         const struct io_options *options, struct io_source *src);
cn_status io_reader_next(struct io_reader *reader, struct exec_batch *out);
cn_status io_reader_schema(struct io_reader *reader, struct io_schema *out);
void io_reader_counts(const struct io_reader *reader, struct io_counts *out);
/* Between two batches of a CSV reader over a seekable, uncompressed UTF-8 source: parked it holds no slab, and unpark
 * reads the text again from the next record. */
cn_status io_reader_park(struct io_reader *reader);
cn_status io_reader_unpark(struct io_reader *reader);
void io_reader_close(struct io_reader *reader);

/* close with commit false, or after any error, calls finish(false); a path sink then removes its staging file. A
 * Parquet writer takes the rows of a ParquetTranspose in (group, column, row) order (plan.h), the schema naming the
 * query's columns. */
cn_status io_writer_open(struct io_writer *writer, struct exec_ctx *ctx, uint8_t format,
                         const struct io_options *options, struct io_sink *sink, const struct io_schema *schema);
cn_status io_writer_push(struct io_writer *writer, const struct exec_batch *batch);
cn_status io_writer_close(struct io_writer *writer, bool commit);
/* The relationships file of a CSV pair, given after open and before the first push; close finishes it after the nodes
 * file and keeps it only when the nodes file was kept. */
void io_writer_pair(struct io_writer *writer, struct io_sink *relationships);
/* Rows written so far: the rows pushed, for Parquet the rows of the groups begun, and for a whole graph its nodes and
 * relationships. */
uint64_t io_writer_rows(const struct io_writer *writer);

/* What Parquet and Arrow IPC need to know about a column's values before its first byte: the largest decimal scale (a
 * negative one counts as 0) in the low 32 bits, and the flags below for its times and datetimes. A ParquetTranspose
 * folds in every non-null cell with io_columnar_note and gives a column's note as the row (-1, column, 0, note), which
 * the Sort puts before every group. */
enum : uint64_t {
    IO_NOTE_SCALE = 0xFFFFFFFFu,
    IO_NOTE_SUB_MICROS = 1ull << 32,  /* a time or datetime with a part finer than a microsecond */
    IO_NOTE_PAST_NANOS = 1ull << 33,  /* a datetime outside int64 nanoseconds */
    IO_NOTE_PAST_MICROS = 1ull << 34, /* a datetime outside int64 microseconds */
};
uint64_t io_columnar_note(uint64_t note, const struct val_ref *value);

#endif
