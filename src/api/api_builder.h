/* Builders of statements and of templates added in pieces (20-c-api.md). A builder keeps its pieces in its own chunk
 * until its end, so a text of any size is added piece by piece: the pieces need not be contiguous, and the compile
 * reads them in order through api_pieces_fill. Private to api/. */
#ifndef CN_API_BUILDER_H
#define CN_API_BUILDER_H

#include "api_stmt.h"

enum : uint32_t { API_BUILDER_PREPARE = 1, API_BUILDER_TEMPLATE = 2 };

/* One piece of a list: its bytes follow the header in the builder's chunk. */
struct api_piece {
    struct api_piece *next;
    uint32_t len;
};

/* A list of pieces in order; len is the sum of their lengths. */
struct api_pieces {
    struct api_piece *first, *last;
    uint64_t len;
};

/* A reader of a list from its start: piece is the piece the last read ended in, start the offset of its first byte. */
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
    uint64_t conn;   /* prepare builders: the handle of their connection */
    uint32_t parent; /* the slot the builder hangs from: its connection, or the database of a template */
    uint32_t kind;
    uint32_t lang;
    uint32_t flags;
    bool failed; /* an append failed: the end refuses */
};

/* A builder of kind with empty lists, in a chunk of its own; *out is null on failure. */
[[nodiscard]] cn_status api_builder_new(struct api_runtime *runtime, struct api_engine *engine, uint32_t kind,
                                        struct api_builder **out, struct base_error *error);
/* Appends bytes to list in pieces of at most API_TEXT_PIECE; a failure leaves the builder failed. */
[[nodiscard]] cn_status api_builder_append(struct api_builder *b, struct api_pieces *list, const uint8_t *bytes,
                                           uint64_t len, struct base_error *error);
void api_pieces_cursor_init(struct api_pieces_cursor *cur, const struct api_pieces *list);
/* An api_text_fill_fn over an api_pieces_cursor: fills dst with n bytes of the list from offset, in order. */
cn_status api_pieces_fill(void *ctx, uint64_t offset, uint8_t *dst, uint32_t n);
/* Frees the builder's chunk and account; the object is the handle's, given back when its last reference goes. */
void api_builder_destroy(struct api_runtime *runtime, void *object);

#endif
