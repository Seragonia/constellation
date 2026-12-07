/* io's writers: the state io_writer holds, the shared output buffer with the outer codec, and the per-format parts. */
#ifndef CN_IO_WRITE_H
#define CN_IO_WRITE_H

#include "exec.h"
#include "io_csv.h"
#include "io_internal.h"
#include "val.h"

/* A writer's output buffer: the codec handle, then the bytes not yet given to the codec or the sink. */
enum : uint32_t { IO_WRITE_BUF_AT = IO_HANDLE_BYTES, IO_WRITE_BUF_BYTES = MEM_SLAB_BYTES - IO_HANDLE_BYTES };

struct io_pq_write;

struct io_write_state {
    struct exec_ctx *ctx;
    struct io_sink *sink;
    const struct io_schema *schema;
    mem_slab work; /* the codec handle, then the buffer */
    mem_slab zout; /* compressed bytes on their way to the sink */
    uint64_t rows;
    uint32_t n_cols;
    uint32_t len; /* bytes in the buffer */
    uint32_t col; /* the column being written, named in errors */
    struct io_csv_dialect dialect;
    cn_slice null_text;
    struct io_pq_write *pq; /* Parquet: its own slab */
    uint8_t format;
    uint8_t codec; /* the outer codec of a text format */
    bool header;
    bool codec_open;
    bool failed;
    bool finished;
};
static_assert(sizeof(struct io_write_state) <= IO_HANDLE_BYTES);

/* Appends bytes to the buffer, handing full buffers on. */
cn_status io_write_put(struct io_write_state *w, const uint8_t *bytes, uint64_t n);
/* Hands the buffer on; at the end, also the codec's last bytes. */
cn_status io_write_flush(struct io_write_state *w, bool end);
/* CN_ERR_EXPORT_LOSSY naming the column being written and why; the export publishes nothing. */
cn_status io_write_lossy(struct io_write_state *w, const char *why);
/* The column's name, cut to cap - 1 bytes, NUL-terminated. */
void io_write_column_name(const struct io_schema *schema, uint64_t index, char *out, uint32_t cap);
/* The tag mask a column's declared tag stands for: one tag, with TRUE standing for both booleans; 0 for any. */
uint32_t io_write_tags(uint8_t tag);

/* Text formats: CSV and TSV rows, N-Triples and N-Quads statements. */
uint32_t io_write_text_tags(uint8_t format);
cn_status io_write_text_open(struct io_write_state *w);
cn_status io_write_text_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row);

/* Parquet. */
uint32_t io_write_pq_tags(void);
cn_status io_write_pq_open(struct io_write_state *w, uint8_t codec);
cn_status io_write_pq_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row);
cn_status io_write_pq_finish(struct io_write_state *w);
void io_write_pq_close(struct io_write_state *w);

#endif
