/* Private to fts: SQLite's Unicode tables, the Porter stemmer and the parser of query expressions. */
#ifndef CN_FTS_INTERNAL_H
#define CN_FTS_INTERNAL_H

#include "fts.h"

/* The tables of SQLite FTS5: simple case folding (remove_diacritics 0, 1 or 2), combining marks and general
 * categories. */
uint32_t fts_unicode_fold(uint32_t code_point, uint8_t remove_diacritics);
bool fts_unicode_is_diacritic(uint32_t code_point);
uint32_t fts_unicode_category(uint32_t code_point);

enum : uint32_t { FTS_PORTER_MIN = 3, FTS_PORTER_MAX = 64 };
/* The KS_FT_STAT counters: the document count and token total under term 0, and the document frequency of each term. */

struct cat_index;
struct store_iter;
struct store_owner;
struct txn;

/* The logical keys of the index (04-format.md), written to buf of FTS_KEY_MAX bytes; fts_key_prefix is the tag, graph
 * and index. */
enum : uint32_t { FTS_KEY_MAX = 2 + 8 + 8 + 1 + 8 + 8 + 8 };
cn_slice fts_key_owner(uint8_t *buf, const struct cat_index *index, const struct store_owner *owner, uint64_t prop);
cn_slice fts_key_doc(uint8_t *buf, const struct cat_index *index, uint64_t doc);
cn_slice fts_key_post(uint8_t *buf, const struct cat_index *index, uint64_t term_id, uint64_t doc);
cn_slice fts_key_stat(uint8_t *buf, const struct cat_index *index, uint8_t stat, uint64_t term_id);
cn_slice fts_key_prefix(uint8_t *buf, uint16_t keyspace, const struct cat_index *index);
/* The single visible inline value at key, copied into out; *found is false when there is none. iter is opened and
 * closed here. */
cn_status fts_point_read(struct store_iter *iter, struct txn *txn, const struct run_ctx *ctx, uint16_t keyspace,
                         const struct cat_index *index, cn_slice key, uint8_t *out, uint32_t cap, uint32_t *len,
                         bool *found);
/* Decodes a KS_FT_DOC value: the owner element and the token count; *id is the node id or rel_id of the owner. */
cn_status fts_doc_decode(const uint8_t *value, uint32_t len, struct store_owner *owner, uint64_t *id, uint64_t *tokens);
/* A KS_FT_STAT sum at the transaction's view; 0 when there is no row. */
cn_status fts_stat_read(struct store_iter *iter, struct txn *txn, const struct run_ctx *ctx,
                        const struct cat_index *index, uint8_t stat, uint64_t term_id, uint64_t *out);

/* fts.search, fts.query and fts.count. */
cn_status fts_search_register(struct exec_funcs *funcs);

/* Stems buf[0, *len) in place when FTS_PORTER_MIN <= *len <= FTS_PORTER_MAX; buf must hold FTS_PORTER_MAX + 1 bytes. */
void fts_porter_stem(uint8_t *buf, uint32_t *len);

/* The output of the fts.query parser, in postfix order: operands, then the operator that joins the last two. */
enum fts_expr_kind : uint8_t {
    FTS_EXPR_TERM_BEGIN = 1, /* flags: FTS_EXPR_QUOTED */
    FTS_EXPR_TERM_BYTES,     /* bytes: the next piece of the term's text, quotes unescaped */
    FTS_EXPR_TERM_END,       /* flags: FTS_EXPR_PREFIX */
    FTS_EXPR_NEAR_BEGIN,
    FTS_EXPR_NEAR_END, /* number: the distance; count: the phrases */
    FTS_EXPR_ALL,      /* every document: the left side of a leading NOT */
    FTS_EXPR_AND,
    FTS_EXPR_OR,
    FTS_EXPR_NOT,
};
enum : uint8_t { FTS_EXPR_QUOTED = 1, FTS_EXPR_PREFIX = 2 };
enum : uint64_t { FTS_NEAR_DEFAULT = 10 };

struct fts_expr_event {
    cn_slice bytes;
    uint64_t number;
    uint64_t count;
    uint64_t position; /* byte offset of the event's first character */
    uint8_t kind;
    uint8_t flags;
    uint8_t pad[6];
};
typedef cn_status fts_expr_emit_fn(void *ctx, const struct fts_expr_event *event);

/* Where nesting goes when the open groups need more than one word: a LIFO of 64-bit words, which is a pc_stack in the
 * engine. */
struct fts_expr_stack {
    cn_status (*push)(void *ctx, uint64_t word);
    cn_status (*pop)(void *ctx, uint64_t *word);
    void *ctx;
};

struct fts_expr {
    struct fts_expr_stack stack;
    fts_expr_emit_fn *emit;
    void *emit_ctx;
    uint64_t offset;   /* bytes consumed */
    uint64_t depth;    /* open groups */
    uint64_t frames;   /* pending operators of the open groups, 3 bits each, the innermost lowest */
    uint64_t start;    /* position of the current term, NEAR or number */
    uint64_t word_len; /* bytes of the current bareword */
    uint64_t number;   /* NEAR distance */
    uint64_t phrases;  /* NEAR phrases */
    uint8_t head[4];   /* a bareword's first bytes, until it cannot be a keyword */
    uint8_t state;
    uint8_t pending; /* operators of the current group waiting for their right side */
    bool expect_operand;
    bool in_near;
    bool near_space; /* whitespace after a bareword NEAR */
    bool done;
};

/* emit and the stack's ctx are borrowed until the parse ends. */
void fts_expr_init(struct fts_expr *parser, const struct fts_expr_stack *stack, fts_expr_emit_fn *emit, void *emit_ctx);
/* chunk: any split of the expression; last ends it. CN_ERR_SYNTAX gives the byte position in err; errors from the stack
 * and from emit pass through. After an error or the last chunk, the parser takes no more input. */
[[nodiscard]] cn_status fts_expr_feed(struct fts_expr *parser, cn_slice chunk, bool last, struct base_error *err);

#endif
