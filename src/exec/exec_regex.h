#ifndef CN_EXEC_REGEX_H
#define CN_EXEC_REGEX_H

#include "exec_internal.h"
#include "pc.h"

enum exec_regex_dialect : uint8_t { EXEC_REGEX_JAVA = 1, EXEC_REGEX_XPATH };
enum exec_regex_mode : uint8_t { EXEC_REGEX_FULL = 1, EXEC_REGEX_SEARCH };

enum rx_op : uint8_t {
    RX_CHAR = 1,
    RX_CLASS,
    RX_SPLIT,
    RX_JMP,
    RX_SAVE,
    RX_ASSERT,
    RX_MATCH,
    RX_BACKREF,
    RX_LOOK,
    RX_LOOK_END,
    RX_MARK,
    RX_CHECK,
};

enum : uint8_t {
    RXF_CI = 1,
    RXF_CI_UNICODE = 2,
    RXF_NEGATE = 4,
    RXF_UNSET_EMPTY = 8,
    RXF_MEMO = 16,
    RXF_NOMEMO = 32,
    RXF_LAZY = 64,
};

enum rx_assert : uint8_t {
    RXA_BEGIN = 1,
    RXA_END,
    RXA_END_FINAL,
    RXA_LINE_BEGIN,
    RXA_LINE_END,
    RXA_WORD,
    RXA_NOT_WORD,
    RXA_FROM,
    RXA_XPATH_LINE_BEGIN,
    RXA_XPATH_LINE_END,
};
enum : uint8_t { RXA_UNIX = 0x80, RXA_UNICODE = 0x40 };

enum rx_look : uint8_t { RXL_AHEAD = 1, RXL_NOT_AHEAD, RXL_BEHIND, RXL_NOT_BEHIND, RXL_ATOMIC };

struct rx_insn {
    uint8_t op;
    uint8_t flags;
    uint16_t pad;
    uint32_t a;
    uint64_t x, y, z;
};
static_assert(sizeof(struct rx_insn) == 32);

struct rx_range {
    uint32_t lo, hi;
};

enum rx_cls : uint8_t {
    RXC_RANGES = 1,
    RXC_CAT,
    RXC_SCRIPT,
    RXC_BLOCK,
    RXC_AND,
    RXC_OR,
    RXC_NOT,
    RXC_SPACE,
    RXC_ALPHABETIC,
    RXC_LOWERCASE,
    RXC_UPPERCASE
};
struct rx_cls_op {
    uint8_t kind;
    uint8_t pad[3];
    uint32_t a, b;
};
static_assert(sizeof(struct rx_cls_op) == 12);

struct rx_mem {
    struct run_ctx *run;
    mem_slab slab;
    uint32_t used;
};
void rx_mem_open(struct rx_mem *mem, struct run_ctx *run);

struct rx_vec {
    struct rx_mem *mem;
    uint8_t *ptr;
    uint64_t cap;
    uint32_t elem;
    bool paged;
    struct pc_array arr;
};
void rx_vec_open(struct rx_vec *vec, struct rx_mem *mem, uint32_t elem, uint64_t want);
void rx_vec_close(struct rx_vec *vec);
cn_status rx_vec_get(struct rx_vec *vec, uint64_t idx, void *dst);
cn_status rx_vec_set(struct rx_vec *vec, uint64_t idx, const void *src);

struct exec_regex {
    struct exec_ctx *ctx;
    struct rx_mem mem;
    struct rx_vec code;
    struct rx_vec cls;
    struct rx_vec ranges;
    uint64_t n_code, n_cls, n_ranges;
    uint32_t n_memo_rows;
    uint32_t n_groups;
    uint32_t n_regs;
    uint64_t steps;
    uint64_t from;
    uint64_t mark;
    bool backtrack;
    uint8_t dialect;
    struct rx_vec caps;
};

/* rx is zeroed, or has its slab in mem already. */
cn_status exec_regex_compile_in(struct exec_ctx *ctx, uint8_t dialect, const struct fn_text *pattern,
                                const struct fn_text *flags, struct exec_regex *rx, bool quiet);
cn_status exec_regex_find(struct exec_regex *rx, const struct fn_text *subject, uint64_t from, uint8_t mode,
                          bool groups, bool *found);
cn_status exec_regex_group(struct exec_regex *rx, uint32_t group, uint64_t *start, uint64_t *end, bool *set);
void exec_regex_close(struct exec_regex *rx);

/* Both keep the programs of the statement's last patterns, so a pattern that no row changes is compiled once. */
cn_status exec_regex_test(struct exec_ctx *ctx, uint8_t dialect, const struct fn_text *pattern,
                          const struct fn_text *flags, const struct fn_text *subject, uint8_t mode, bool quiet,
                          bool *found);
cn_status exec_regex_replace(struct exec_ctx *ctx, const struct fn_text *pattern, const struct fn_text *flags,
                             const struct fn_text *subject, const struct fn_text *replacement, struct fn_out *result,
                             bool quiet, bool *failed);

#endif
