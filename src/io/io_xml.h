/* The streaming XML 1.0 tokenizer through which GraphML and RDF/XML are read: namespaces are resolved, entities and
 * character references expanded, and text decoded to UTF-8. Every name, attribute value and piece of text that an event
 * gives is a span of the event's text, which stays readable until the next io_xml_next. */
#ifndef CN_IO_XML_H
#define CN_IO_XML_H

#include "io_conv.h"
#include "io_read.h"

#define IO_XML_NS "http://www.w3.org/XML/1998/namespace"

enum io_xml_kind : uint8_t { IO_XML_START = 1, IO_XML_END, IO_XML_TEXT, IO_XML_DONE };

/* pos and len, in bytes of the event's text. */
struct io_xml_span {
    uint64_t pos;
    uint64_t len;
};

/* ns.len 0 means no namespace. xml:lang and xml:base come with ns IO_XML_NS; xmlns declarations are not attributes. */
struct io_xml_attr {
    struct io_xml_span ns;
    struct io_xml_span local;
    struct io_xml_span value;
};

/* START names an element and gives its attribute count; an empty element <a/> gives START, then END. END names the
 * element that it closes. TEXT is a piece of character data, CDATA sections included, and a run of text may come in
 * several pieces; text outside the root element is never given. DONE follows the END of the root element. offset is the
 * document byte where the event's markup or text starts. */
struct io_xml_event {
    struct io_xml_span ns;
    struct io_xml_span local;
    struct io_xml_span text;
    uint64_t offset;
    uint32_t n_attrs;
    uint8_t kind;
};

/* The tokenizer's state, which the caller holds; its buffers are slabs and paged structures of ctx. */
struct io_xml {
    alignas(8) uint8_t state[2000];
};

/* options gives xml_entities_max, xml_depth_max and xml_expansion_max; 0 in any of them means the default (10,000
 * entity references, entity nesting of 8, 16 MiB of expansion per document). */
cn_status io_xml_open(struct io_xml *x, struct run_ctx *ctx, const struct io_options *options, struct io_conv_in *in);
/* The next event. A document that is not well-formed gives CN_ERR_IMPORT_CORRUPT with *err, an external entity
 * reference gives CN_ERR_UNSUPPORTED, and going past a limit gives CN_ERR_IMPORT_LIMIT. */
cn_status io_xml_next(struct io_xml *x, struct io_xml_event *ev, struct io_conv_error *err);
/* Attribute i, counted from 0, of the last START. */
cn_status io_xml_attr(struct io_xml *x, uint32_t i, struct io_xml_attr *out);
/* The text into which the spans of the last event index. */
struct io_nt_line *io_xml_text(struct io_xml *x);
void io_xml_close(struct io_xml *x);

#endif
