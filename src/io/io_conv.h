/* Document converters: a document read forward once and written as a text format the CSV reader frames, N-Quads or
 * JSON Lines, which then reads it from temp. A converter keeps its state in paged structures, never a tree in RAM. */
#ifndef CN_IO_CONV_H
#define CN_IO_CONV_H

#include "io.h"
#include "tmp.h"

/* The document's bytes in order, after the outer codec; *got 0 at its end. */
struct io_conv_in {
    cn_status (*read)(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got);
    void *ctx;
};

/* A refused document: the offset of the offending byte in the document and a static reason. */
struct io_conv_error {
    uint64_t offset;
    const char *reason;
};

/* Each converter appends its whole output to out, created by the caller. A document it refuses is
 * CN_ERR_IMPORT_CORRUPT with *err set (CN_ERR_UNSUPPORTED or CN_ERR_UNSUPPORTED_RDF12 for a feature refused by name,
 * CN_ERR_IMPORT_LIMIT past an XML limit of options); any other status comes from in, temp or memory. */

cn_status io_conv_base(const struct base_src *src, struct tmp_stream *pool);

/* RDF/XML as N-Quads, every quad in the default graph. */
cn_status io_conv_rdfxml(struct run_ctx *ctx, const struct io_options *options, struct io_conv_in *in,
                         struct tmp_stream *out, struct io_conv_error *err);

/* GraphML as JSON Lines: one object per node, or with edges one per edge. */
cn_status io_conv_graphml(struct run_ctx *ctx, const struct io_options *options, bool edges, struct io_conv_in *in,
                          struct tmp_stream *out, struct io_conv_error *err);

/* An Arrow IPC stream or file, read by position from a seekable source, as the arrow_c byte form of io_arrow.h. */
cn_status io_conv_arrow_ipc(struct run_ctx *ctx, struct io_source *src, bool file, struct tmp_stream *out,
                            struct io_conv_error *err);

/* JSON-LD as N-Quads. */
cn_status io_conv_jsonld(struct run_ctx *ctx, const struct io_options *options, struct io_conv_in *in,
                         struct tmp_stream *out, struct io_conv_error *err);

#endif
