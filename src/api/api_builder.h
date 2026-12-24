/* Statement and template builders (20-c-api.md). */
#ifndef CN_API_BUILDER_H
#define CN_API_BUILDER_H

#include "api_stmt.h"

enum : uint32_t { API_BUILDER_PREPARE = 1, API_BUILDER_TEMPLATE = 2 };

/* Reads a list from its start. piece is the piece the last read ended in, and start is the offset of its first byte. */
struct api_pieces_cursor {
    const struct api_piece *first, *piece;
    uint64_t start;
};

struct api_builder {
    struct api_engine *engine;
    mem_account account;
    mem_chunk chunk;
    struct api_pieces name; /* template builders only */
    struct api_pieces text;
    struct tmp_stream tail;
    uint64_t conn;   /* prepare builders: the handle of their connection */
    uint32_t parent; /* the slot the builder hangs from: its connection, or the database of a template */
    uint32_t kind;
    uint32_t lang;
    uint32_t flags;
    bool failed; /* an append failed: the end refuses */
};

/* A builder of kind with empty lists, in a chunk of its own. *out is null on failure. */
[[nodiscard]] cn_status api_builder_new(struct api_runtime *runtime, struct api_engine *engine, uint32_t kind,
                                        struct api_builder **out, struct base_error *error);
/* Appends bytes to list in pieces of at most API_TEXT_PIECE. A failure leaves the builder failed. */
[[nodiscard]] cn_status api_builder_append(struct api_builder *b, struct api_pieces *list, const uint8_t *bytes,
                                           uint64_t len, struct base_error *error);
void api_pieces_cursor_init(struct api_pieces_cursor *cur, const struct api_pieces *list);
/* An api_text_fill_fn over an api_pieces_cursor: fills dst with n bytes of the list from offset, in order. */
cn_status api_pieces_fill(void *ctx, uint64_t offset, uint8_t *dst, uint32_t n);
/* Frees the builder's chunk and account. The object belongs to the handle and is given back when its last reference
 * goes. */
void api_builder_destroy(struct api_runtime *runtime, void *object);

#endif
