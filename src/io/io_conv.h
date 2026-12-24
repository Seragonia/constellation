/* Document converters: each reads a document forward once and writes it to temp as a text format, which is then read
 * from there: CSV that the CSV reader frames, N-Quads or JSON Lines. A converter keeps its state in paged structures,
 * never in a tree in RAM. */
#ifndef CN_IO_CONV_H
#define CN_IO_CONV_H

#include "io.h"
#include "tmp.h"

/* The document's bytes in order, after the outer codec; *got is 0 at the end. */
struct io_conv_in {
    cn_status (*read)(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got);
    void *ctx;
};

enum : uint32_t { IO_CONV_NAME_BYTES = 200 }; /* of an address named in a reason */

/* Refused document: offset to the byte that caused the error and a reason, static or in text. */
struct io_conv_error {
    uint64_t offset;
    const char *reason;
    char text[IO_CONV_NAME_BYTES + 64];
};

/* Each converter appends its whole output to out, which the caller creates. A document that it refuses gives
 * CN_ERR_IMPORT_CORRUPT with *err set (CN_ERR_UNSUPPORTED or CN_ERR_UNSUPPORTED_RDF12 for a feature refused by name,
 * CN_ERR_IMPORT_LIMIT past an XML limit of options); any other status comes from in, temp or memory. */

cn_status io_conv_base(const struct base_src *src, struct tmp_stream *pool);

/* RDF/XML as N-Quads, with every quad in the default graph. */
cn_status io_conv_rdfxml(struct run_ctx *ctx, const struct io_options *options, struct io_conv_in *in,
                         struct tmp_stream *out, struct io_conv_error *err);

/* GraphML as JSON Lines: one object per node or, with edges, one per edge. */
cn_status io_conv_graphml(struct run_ctx *ctx, const struct io_options *options, bool edges, struct io_conv_in *in,
                          struct tmp_stream *out, struct io_conv_error *err);

/* An Arrow IPC stream or file, read by position from a seekable source and written in the arrow_c byte form of
 * io_arrow.h. */
cn_status io_conv_arrow_ipc(struct run_ctx *ctx, struct io_source *src, bool file, struct tmp_stream *out,
                            struct io_conv_error *err);

/* JSON-LD as N-Quads. */
cn_status io_conv_jsonld(struct run_ctx *ctx, const struct io_options *options, struct io_conv_in *in,
                         struct tmp_stream *out, struct io_conv_error *err);

#endif
