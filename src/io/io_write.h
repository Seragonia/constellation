/* The writers of io: the state that io_writer holds, the shared output buffer with the outer codec, and the per-format
 * parts. */
#ifndef CN_IO_WRITE_H
#define CN_IO_WRITE_H

#include "exec.h"
#include "io_csv.h"
#include "io_internal.h"
#include "val.h"

/* A writer's output buffer: the codec handle, then the bytes not yet given to the codec or the sink. */
enum : uint32_t { IO_WRITE_BUF_AT = IO_HANDLE_BYTES, IO_WRITE_BUF_BYTES = MEM_SLAB_BYTES - IO_HANDLE_BYTES };

struct io_pq_write;
struct io_graph_write;
struct io_arrow_write;
struct io_json_write;

struct io_write_state {
    struct exec_ctx *ctx;
    struct io_sink *sink;         /* the sink being written */
    struct io_sink *first;        /* the sink given at open */
    struct io_sink *second;       /* a CSV pair's relationships file */
    struct io_graph_write *graph; /* GraphML and CSV pairs: in graph_slab */
    mem_slab graph_slab;
    const struct io_schema *schema;
    mem_slab work; /* the codec handle, then the buffer */
    mem_slab zout; /* compressed bytes on their way to the sink */
    uint64_t rows;
    uint32_t n_cols;
    uint32_t len; /* bytes in the buffer */
    uint32_t col; /* the column being written, named in errors */
    struct io_csv_dialect dialect;
    struct base_src null_text;
    struct io_pq_write *pq;       /* Parquet: its own slab */
    struct io_arrow_write *arrow; /* Arrow IPC: its own slab */
    struct io_json_write *json;   /* JSON Lines and JSON: its own slab */
    uint8_t format;
    uint8_t codec; /* the outer codec of a text format */
    bool header;
    bool codec_open;
    bool failed;
};
static_assert(sizeof(struct io_write_state) <= IO_HANDLE_BYTES);

/* Appends bytes to buffer, passing full buffers. */
cn_status io_write_put(struct io_write_state *w, const uint8_t *bytes, uint64_t n);
/* Hands the buffer on and, at the end, also the last bytes of the codec. */
cn_status io_write_flush(struct io_write_state *w, bool end);
/* Gives CN_ERR_EXPORT_LOSSY, naming the column being written and why; the export publishes nothing. */
cn_status io_write_lossy(struct io_write_state *w, const char *why);

/* The digits of a decimal given as count > 0 little-endian 4-byte limbs of 9 digits each. */
static inline uint32_t io_write_decimal_digits(const uint8_t *limbs, uint64_t count)
{
    uint32_t top = base_le32(limbs + (count - 1) * 4), digits = 1;
    while (top >= 10) top /= 10, digits++;
    return (uint32_t)(count - 1) * 9 + digits;
}

/* Ends the first sink's bytes, the codec's included, and writes to the second sink from then on. */
cn_status io_write_switch(struct io_write_state *w);

/* Text formats: CSV and TSV rows; N-Triples, N-Quads, Turtle, TriG, RDF/XML and JSON-LD statements; GraphML and CSV
 * pairs. finish writes what closes the document. */
uint32_t io_write_text_tags(uint8_t format);
cn_status io_write_text_open(struct io_write_state *w);
cn_status io_write_text_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row);
cn_status io_write_text_finish(struct io_write_state *w);
cn_status io_write_graph_open(struct io_write_state *w);
void io_write_graph_close(struct io_write_state *w);

/* String bytes escaped for a JSON string; a string, an IRI or their large form as a JSON string, quotes included. */
cn_status io_write_json_bytes(struct io_write_state *w, const uint8_t *bytes, uint32_t n);
cn_status io_write_json_string(struct io_write_state *w, const val_ref *v);

/* JSON Lines and JSON: one object per row, keyed by the column names. */
uint32_t io_write_json_tags(void);
cn_status io_write_json_open(struct io_write_state *w);
cn_status io_write_json_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row);
cn_status io_write_json_finish(struct io_write_state *w);
void io_write_json_close(struct io_write_state *w);

/* Arrow IPC stream and file, over the same rows as Parquet: one record batch per group. */
uint32_t io_write_arrow_tags(void);
cn_status io_write_arrow_open(struct io_write_state *w);
cn_status io_write_arrow_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row);
cn_status io_write_arrow_finish(struct io_write_state *w);
void io_write_arrow_close(struct io_write_state *w);

/* Parquet. */
uint32_t io_write_pq_tags(void);
cn_status io_write_pq_open(struct io_write_state *w, uint8_t codec);
cn_status io_write_pq_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row);
cn_status io_write_pq_finish(struct io_write_state *w);
void io_write_pq_close(struct io_write_state *w);

#endif
