#include "exec_regex.h"

#include <stdio.h>
#include <string.h>

enum rx_node_kind : uint8_t {
    N_CHAR = 1,
    N_SET,
    N_ASSERT,
    N_BACKREF,
    N_CONCAT,
    N_ALT,
    N_GROUP,
    N_REP,
    N_LOOK,
    C_RANGE,
    C_PROP,
    C_UNION,
    C_AND,
};

enum : uint8_t { NF_CI = 1, NF_UNICODE = 2, NF_LAZY = 4, NF_NEG = 8, NF_UNSET_EMPTY = 16 };
enum : uint32_t { PROP_CAT = 1, PROP_SCRIPT, PROP_BLOCK, PROP_SPACE, PROP_LOWER, PROP_UPPER, PROP_ALPHABETIC };
enum : uint32_t {
    P_CI = 1,
    P_UNICODE = 2,
    P_MULTI = 4,
    P_DOTALL = 8,
    P_COMMENTS = 16,
    P_UNIX = 32,
    P_QUOTE = 64,
    P_QUOTING = 128,
    P_UNICODE_CLASS = 256,
};
enum : uint32_t { REP_INF = UINT32_MAX };
enum : uint8_t { ESC_NONE = 1, ESC_CHAR, ESC_CLASS, ESC_ATOM };

struct rx_node {
    uint8_t kind;
    uint8_t flags;
    uint16_t pad;
    uint32_t group;
    uint64_t child, next;
    uint64_t val, hi;
    uint32_t min, max;
    uint64_t min_len, max_len;
};
static_assert(sizeof(struct rx_node) == 64);

struct rx_frame {
    uint8_t kind;
    uint8_t look;
    uint16_t pad;
    uint32_t group;
    uint32_t saved_flags;
    uint32_t pad2;
    uint64_t alt_head, alt_tail;
    uint64_t cat_head, cat_tail, cat_prev;
};
static_assert(sizeof(struct rx_frame) == 56);

struct rx_cframe {
    uint64_t uni_head, uni_tail;
    uint64_t and_head, and_tail;
    uint8_t neg, subtract, first, subtracted;
    uint8_t pad[4];
};
static_assert(sizeof(struct rx_cframe) == 40);

struct rx_name {
    uint64_t at;
    uint32_t len;
    uint32_t group;
};
static_assert(sizeof(struct rx_name) == 16);

struct rx_cc {
    uint64_t node, cur, pc, pend, reg;
    uint32_t stage;
    uint32_t pad;
};
static_assert(sizeof(struct rx_cc) == 48);

struct rx_clsc {
    uint64_t node, cur, items;
    uint8_t started;
    uint8_t pad[7];
};
static_assert(sizeof(struct rx_clsc) == 32);

struct rx_build {
    struct exec_ctx *ctx;
    struct exec_regex *rx;
    struct fn_cps cps;
    uint64_t at;
    uint32_t cp;
    bool end;
    uint8_t dialect;
    bool just_quantified;
    bool quiet;
    uint32_t flags;
    struct pc_array nodes, frames, cframes, names, name_bytes, comp, cls_comp;
    uint64_t n_nodes, depth, n_cframes, n_names, n_name_bytes, n_comp, n_cls_comp;
    uint32_t n_groups;
    uint32_t look_depth, guard_depth;
    uint64_t max_ref;
    bool backref, look;
    uint64_t root;
};

static uint64_t sat_add(uint64_t a, uint64_t b)
{
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

static uint64_t sat_mul(uint64_t a, uint64_t b)
{
    if (a == 0 || b == 0) return 0;
    return a > UINT64_MAX / b ? UINT64_MAX : a * b;
}

static cn_status fail(struct rx_build *b, const char *reason)
{
    if (b->quiet) return CN_ERR_ARGUMENT;
    char text[160];
    int len = snprintf(text, sizeof text, "%s at byte %llu", reason,
                       (unsigned long long)(b->end ? b->cps.pos : b->at));
    cn_slice slice = {(const uint8_t *)text, (size_t)len};
    return exec_error(b->ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_REGEX_SYNTAX, &slice, 1);
}

static cn_status node_get(struct rx_build *b, uint64_t idx, struct rx_node *node)
{
    return pc_array_get(&b->nodes, idx, node);
}

static cn_status node_put(struct rx_build *b, uint64_t idx, const struct rx_node *node)
{
    return pc_array_set(&b->nodes, idx, node);
}

static cn_status node_new(struct rx_build *b, const struct rx_node *node, uint64_t *idx)
{
    *idx = b->n_nodes++;
    return node_put(b, *idx, node);
}

static struct rx_node leaf(uint8_t kind, uint64_t min_len, uint64_t max_len)
{
    return (struct rx_node){.kind = kind, .min_len = min_len, .max_len = max_len};
}

static cn_status list_append(struct rx_build *b, uint64_t *head, uint64_t *tail, uint64_t node)
{
    if (*tail != 0) {
        struct rx_node last;
        CN_TRY(node_get(b, *tail, &last));
        last.next = node;
        CN_TRY(node_put(b, *tail, &last));
    } else {
        *head = node;
    }
    *tail = node;
    return CN_OK;
}

static cn_status list_lengths(struct rx_build *b, uint64_t head, bool alternatives, uint64_t *min_len,
                              uint64_t *max_len)
{
    uint64_t sum_min = 0, sum_max = 0, alt_min = UINT64_MAX, alt_max = 0;
    bool any = false;
    for (uint64_t at = head; at != 0;) {
        struct rx_node node;
        CN_TRY(node_get(b, at, &node));
        any = true;
        sum_min = sat_add(sum_min, node.min_len);
        sum_max = sat_add(sum_max, node.max_len);
        if (node.min_len < alt_min) alt_min = node.min_len;
        if (node.max_len > alt_max) alt_max = node.max_len;
        at = node.next;
    }
    if (alternatives) {
        *min_len = any ? alt_min : 0;
        *max_len = alt_max;
    } else {
        *min_len = sum_min;
        *max_len = sum_max;
    }
    return CN_OK;
}

static cn_status frame_get(struct rx_build *b, uint64_t idx, struct rx_frame *frame)
{
    return pc_array_get(&b->frames, idx, frame);
}

static cn_status frame_put(struct rx_build *b, uint64_t idx, const struct rx_frame *frame)
{
    return pc_array_set(&b->frames, idx, frame);
}

static cn_status frame_push(struct rx_build *b, uint8_t kind, uint32_t group, uint8_t look)
{
    struct rx_frame frame = {.kind = kind, .group = group, .look = look, .saved_flags = b->flags};
    CN_TRY(frame_put(b, b->depth, &frame));
    b->depth++;
    return CN_OK;
}

static cn_status cframe_get(struct rx_build *b, uint64_t idx, struct rx_cframe *cf)
{
    return pc_array_get(&b->cframes, idx, cf);
}

static cn_status cframe_put(struct rx_build *b, uint64_t idx, const struct rx_cframe *cf)
{
    return pc_array_set(&b->cframes, idx, cf);
}

static cn_status advance(struct rx_build *b)
{
    if (b->end) return CN_OK;
    uint32_t len = 0;
    cn_status status = fn_cps_next(&b->cps, &b->cp, &len);
    if (status == CN_EOF) {
        b->end = true;
        b->cp = 0;
        return CN_OK;
    }
    return status;
}

static cn_status peek_next(struct rx_build *b, uint32_t *cp, bool *end)
{
    struct fn_cps probe = b->cps;
    uint32_t len = 0;
    cn_status status = fn_cps_next(&probe, cp, &len);
    *end = status == CN_EOF;
    if (*end) *cp = 0;
    return *end || status == CN_OK ? CN_OK : status;
}

static bool is_digit(uint32_t c)
{
    return c >= '0' && c <= '9';
}

static bool is_alnum(uint32_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static int digit_value(uint32_t c, uint32_t radix)
{
    int d = -1;
    if (c >= '0' && c <= '9')
        d = (int)(c - '0');
    else if (c >= 'a' && c <= 'f')
        d = (int)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
        d = (int)(c - 'A' + 10);
    return d >= 0 && (uint32_t)d < radix ? d : -1;
}

static cn_status read_hex(struct rx_build *b, uint32_t n, bool braces, uint32_t *value)
{
    uint64_t v = 0;
    uint32_t got = 0;
    if (braces) {
        if (b->end || b->cp != '{') return fail(b, "illegal hexadecimal escape sequence");
        CN_TRY(advance(b));
    }
    while (!b->end && (braces ? b->cp != '}' : got < n)) {
        int d = digit_value(b->cp, 16);
        if (d < 0) return fail(b, "illegal hexadecimal escape sequence");
        v = v * 16 + (uint64_t)d;
        if (v > 0x10FFFF) return fail(b, "hexadecimal escape sequence is above U+10FFFF");
        got++;
        CN_TRY(advance(b));
    }
    if (braces ? (b->end || got == 0) : got != n) return fail(b, "illegal hexadecimal escape sequence");
    if (braces) CN_TRY(advance(b));
    *value = (uint32_t)v;
    return CN_OK;
}

static const struct rx_range xml_name_start[] = {
    {':', ':'},       {'A', 'Z'},       {'_', '_'},       {'a', 'z'},         {0xC0, 0xD6},     {0xD8, 0xF6},
    {0xF8, 0x2FF},    {0x370, 0x37D},   {0x37F, 0x1FFF},  {0x200C, 0x200D},   {0x2070, 0x218F}, {0x2C00, 0x2FEF},
    {0x3001, 0xD7FF}, {0xF900, 0xFDCF}, {0xFDF0, 0xFFFD}, {0x10000, 0xEFFFF},
};
static const struct rx_range xml_name_more[] = {
    {'-', '.'}, {'0', '9'}, {0xB7, 0xB7}, {0x300, 0x36F}, {0x203F, 0x2040},
};
static const struct rx_range java_space[] = {{9, 13}, {32, 32}};
static const struct rx_range java_word[] = {{'0', '9'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}};
static const struct rx_range java_digit[] = {{'0', '9'}};
static const struct rx_range java_hspace[] = {
    {9, 9},           {32, 32},         {0xA0, 0xA0},     {0x1680, 0x1680}, {0x180E, 0x180E},
    {0x2000, 0x200A}, {0x202F, 0x202F}, {0x205F, 0x205F}, {0x3000, 0x3000},
};
static const struct rx_range java_vspace[] = {{10, 13}, {0x85, 0x85}, {0x2028, 0x2029}};
static const struct rx_range xpath_space[] = {{9, 10}, {13, 13}, {32, 32}};
static const struct rx_range line_terms[] = {{10, 10}, {13, 13}, {0x85, 0x85}, {0x2028, 0x2029}};
static const struct rx_range line_term_unix[] = {{10, 10}};
static const struct rx_range xpath_line_terms[] = {{10, 10}, {13, 13}};
static const struct rx_range any_char[] = {{0, 0x10FFFF}};

static cn_status make_range(struct rx_build *b, uint64_t lo, uint64_t hi, uint64_t *node)
{
    struct rx_node n = leaf(C_RANGE, 1, 1);
    n.val = lo;
    n.hi = hi;
    return node_new(b, &n, node);
}

static cn_status make_union(struct rx_build *b, const struct rx_range *first, uint32_t n_first,
                            const struct rx_range *second, uint32_t n_second, uint64_t *node)
{
    uint64_t head = 0, tail = 0;
    for (uint32_t i = 0; i < n_first + n_second; i++) {
        const struct rx_range *r = i < n_first ? &first[i] : &second[i - n_first];
        uint64_t item = 0;
        CN_TRY(make_range(b, r->lo, r->hi, &item));
        CN_TRY(list_append(b, &head, &tail, item));
    }
    struct rx_node uni = leaf(C_UNION, 1, 1);
    uni.child = head;
    return node_new(b, &uni, node);
}

static cn_status list_node(struct rx_build *b, uint8_t kind, uint64_t child, uint64_t *node)
{
    struct rx_node n = leaf(kind, 1, 1);
    n.child = child;
    return node_new(b, &n, node);
}

static cn_status set_negated(struct rx_build *b, uint64_t node, bool neg)
{
    if (!neg) return CN_OK;
    struct rx_node n;
    CN_TRY(node_get(b, node, &n));
    n.flags |= NF_NEG;
    return node_put(b, node, &n);
}

static cn_status make_prop(struct rx_build *b, uint64_t value, bool neg, uint64_t *node)
{
    struct rx_node n = leaf(C_PROP, 1, 1);
    n.val = value;
    if (neg) n.flags = NF_NEG;
    return node_new(b, &n, node);
}

static uint64_t prop_value(uint32_t kind, uint64_t value)
{
    return ((uint64_t)kind << 32) | value;
}

static uint32_t category_mask(const uint8_t *name, uint32_t n)
{
    uint32_t mask = 0;
    if (n == 2) {
        int idx = base_ucd_category_find(name, 2);
        return idx >= 0 && idx < 32 ? 1u << idx : 0;
    }
    uint8_t two[2] = {name[0], 'a'};
    for (uint32_t c = 'a'; c <= 'z'; c++) {
        two[1] = (uint8_t)c;
        int idx = base_ucd_category_find(two, 2);
        if (idx >= 0 && idx < 32) mask |= 1u << idx;
    }
    return mask;
}

static uint64_t property_value(uint8_t dialect, const uint8_t *name, uint32_t n)
{
    uint32_t mask = 0;
    if (dialect == EXEC_REGEX_XPATH) {
        if (n > 2 && name[0] == 'I' && name[1] == 's') {
            int block = base_ucd_block_find(name + 2, n - 2);
            return block >= 0 ? prop_value(PROP_BLOCK, (uint64_t)block) : 0;
        }
        mask = n <= 2 ? category_mask(name, n) : 0;
        return mask != 0 ? prop_value(PROP_CAT, mask) : 0;
    }
    static const char *const binary[] = {"IsAlphabetic", "IsLowercase", "IsUppercase", "IsWhite_Space"};
    static const uint32_t binary_kind[] = {PROP_ALPHABETIC, PROP_LOWER, PROP_UPPER, PROP_SPACE};
    for (uint32_t k = 0; k < sizeof binary / sizeof binary[0]; k++)
        if (n == strlen(binary[k]) && memcmp(name, binary[k], n) == 0) return prop_value(binary_kind[k], 0);
    if (n > 2 && name[0] == 'I' && name[1] == 'n') {
        int block = base_ucd_block_find(name + 2, n - 2);
        return block >= 0 ? prop_value(PROP_BLOCK, (uint64_t)block) : 0;
    }
    if (n > 2 && name[0] == 'I' && name[1] == 's') {
        int script = base_ucd_script_find(name + 2, n - 2);
        if (script >= 0) return prop_value(PROP_SCRIPT, (uint64_t)script);
        mask = n - 2 <= 2 ? category_mask(name + 2, n - 2) : 0;
        return mask != 0 ? prop_value(PROP_CAT, mask) : 0;
    }
    static const char *const keys[] = {"script=", "sc=", "block=", "blk=", "general_category=", "gc="};
    for (uint32_t k = 0; k < sizeof keys / sizeof keys[0]; k++) {
        size_t len = strlen(keys[k]);
        if (n <= len || memcmp(name, keys[k], len) != 0) continue;
        const uint8_t *value = name + len;
        uint32_t value_len = n - (uint32_t)len;
        if (k < 2) {
            int script = base_ucd_script_find(value, value_len);
            return script >= 0 ? prop_value(PROP_SCRIPT, (uint64_t)script) : 0;
        }
        if (k < 4) {
            int block = base_ucd_block_find(value, value_len);
            return block >= 0 ? prop_value(PROP_BLOCK, (uint64_t)block) : 0;
        }
        mask = value_len <= 2 ? category_mask(value, value_len) : 0;
        return mask != 0 ? prop_value(PROP_CAT, mask) : 0;
    }
    mask = n <= 2 ? category_mask(name, n) : 0;
    return mask != 0 ? prop_value(PROP_CAT, mask) : 0;
}

static cn_status union_items(struct rx_build *b, const uint64_t *items, uint32_t n, uint64_t *node)
{
    uint64_t head = 0, tail = 0;
    for (uint32_t i = 0; i < n; i++) CN_TRY(list_append(b, &head, &tail, items[i]));
    struct rx_node uni = leaf(C_UNION, 1, 1);
    uni.child = head;
    return node_new(b, &uni, node);
}

static const char *const posix_names[] = {"Lower",  "Upper", "ASCII", "Alpha", "Digit",  "Alnum", "Punct",
                                          "Graph",  "Print", "Blank", "Cntrl", "XDigit", "Space"};

static int posix_index(const uint8_t *name, uint32_t n)
{
    for (uint32_t i = 0; i < sizeof posix_names / sizeof posix_names[0]; i++)
        if (strlen(posix_names[i]) == n && memcmp(name, posix_names[i], n) == 0) return (int)i;
    return -1;
}

static cn_status posix_ranges(struct rx_build *b, int which, uint64_t *node)
{
    static const struct rx_range lower[] = {{'a', 'z'}}, upper[] = {{'A', 'Z'}}, ascii[] = {{0, 0x7f}},
                                 alpha[] = {{'A', 'Z'}, {'a', 'z'}}, digit[] = {{'0', '9'}},
                                 alnum[] = {{'0', '9'}, {'A', 'Z'}, {'a', 'z'}}, punct[] = {{0x21, 0x2f}, {0x3a, 0x40}, {0x5b, 0x60}, {0x7b, 0x7e}},
                                 graph[] = {{0x21, 0x7e}}, print[] = {{0x20, 0x7e}}, blank[] = {{9, 9}, {32, 32}},
                                 cntrl[] = {{0, 0x1f}, {0x7f, 0x7f}}, xdigit[] = {{'0', '9'}, {'A', 'F'}, {'a', 'f'}},
                                 space[] = {{9, 13}, {32, 32}};
    static const struct rx_range *const sets[] = {lower, upper, ascii, alpha, digit, alnum, punct,
                                                  graph, print, blank, cntrl, xdigit, space};
    static const uint32_t counts[] = {1, 1, 1, 2, 1, 3, 4, 1, 1, 2, 2, 3, 2};
    return make_union(b, sets[which], counts[which], nullptr, 0, node);
}

static cn_status posix_unicode(struct rx_build *b, int which, uint64_t *node)
{
    uint64_t items[5];
    uint32_t cc = category_mask((const uint8_t *)"Cc", 2), cs = category_mask((const uint8_t *)"Cs", 2),
             cn = category_mask((const uint8_t *)"Cn", 2), zs = category_mask((const uint8_t *)"Zs", 2),
             zl = category_mask((const uint8_t *)"Zl", 2), zp = category_mask((const uint8_t *)"Zp", 2);
    switch (which) {
    case 0: return make_prop(b, prop_value(PROP_LOWER, 0), false, node);
    case 1: return make_prop(b, prop_value(PROP_UPPER, 0), false, node);
    case 3: return make_prop(b, prop_value(PROP_ALPHABETIC, 0), false, node);
    case 4: return make_prop(b, prop_value(PROP_CAT, category_mask((const uint8_t *)"Nd", 2)), false, node);
    case 5:
        CN_TRY(make_prop(b, prop_value(PROP_ALPHABETIC, 0), false, &items[0]));
        CN_TRY(make_prop(b, prop_value(PROP_CAT, category_mask((const uint8_t *)"Nd", 2)), false, &items[1]));
        return union_items(b, items, 2, node);
    case 6: return make_prop(b, prop_value(PROP_CAT, category_mask((const uint8_t *)"P", 1)), false, node);
    case 7: return make_prop(b, prop_value(PROP_CAT, cc | cs | cn | zs | zl | zp), true, node);
    case 8: return make_prop(b, prop_value(PROP_CAT, cc | cs | cn | zl | zp), true, node);
    case 9:
        CN_TRY(make_prop(b, prop_value(PROP_CAT, zs), false, &items[0]));
        CN_TRY(make_range(b, 9, 9, &items[1]));
        return union_items(b, items, 2, node);
    case 10: return make_prop(b, prop_value(PROP_CAT, cc), false, node);
    case 11:
        CN_TRY(make_prop(b, prop_value(PROP_CAT, category_mask((const uint8_t *)"Nd", 2)), false, &items[0]));
        CN_TRY(make_range(b, 'A', 'F', &items[1]));
        CN_TRY(make_range(b, 'a', 'f', &items[2]));
        CN_TRY(make_range(b, 0xFF21, 0xFF26, &items[3]));
        CN_TRY(make_range(b, 0xFF41, 0xFF46, &items[4]));
        return union_items(b, items, 5, node);
    case 12: return make_prop(b, prop_value(PROP_SPACE, 0), false, node);
    default: return posix_ranges(b, which, node);
    }
}

static cn_status posix_node(struct rx_build *b, int which, bool neg, uint64_t *node)
{
    if (b->flags & P_UNICODE_CLASS) CN_TRY(posix_unicode(b, which, node));
    else CN_TRY(posix_ranges(b, which, node));
    return set_negated(b, *node, neg);
}

static cn_status read_property(struct rx_build *b, bool neg, uint64_t *node)
{
    uint8_t name[128];
    uint32_t n = 0;
    if (b->end) return fail(b, "illegal property escape");
    if (b->cp != '{') {
        if (b->cp >= 0x80) return fail(b, "unknown character property name");
        name[n++] = (uint8_t)b->cp;
        CN_TRY(advance(b));
    } else {
        CN_TRY(advance(b));
        while (!b->end && b->cp != '}') {
            if (b->cp >= 0x80 || n == sizeof name) return fail(b, "unknown character property name");
            name[n++] = (uint8_t)b->cp;
            CN_TRY(advance(b));
        }
        if (b->end) return fail(b, "unclosed character property");
        CN_TRY(advance(b));
    }
    int posix = b->dialect == EXEC_REGEX_JAVA ? posix_index(name, n) : -1;
    if (posix >= 0) return posix_node(b, posix, neg, node);
    uint64_t value = property_value(b->dialect, name, n);
    if (value == 0) return fail(b, "unknown character property name");
    return make_prop(b, value, neg, node);
}

static cn_status predefined(struct rx_build *b, uint32_t letter, uint64_t *node)
{
    bool upper = letter >= 'A' && letter <= 'Z';
    uint32_t lower = upper ? letter + 32 : letter;
    if (b->dialect == EXEC_REGEX_XPATH) {
        switch (lower) {
        case 'd': return make_prop(b, prop_value(PROP_CAT, category_mask((const uint8_t *)"Nd", 2)), upper, node);
        case 'w': {
            uint32_t other = category_mask((const uint8_t *)"P", 1) | category_mask((const uint8_t *)"Z", 1) |
                             category_mask((const uint8_t *)"C", 1);
            return make_prop(b, prop_value(PROP_CAT, other), !upper, node);
        }
        case 's': CN_TRY(make_union(b, xpath_space, 3, nullptr, 0, node)); return set_negated(b, *node, upper);
        case 'i': CN_TRY(make_union(b, xml_name_start, 16, nullptr, 0, node)); return set_negated(b, *node, upper);
        case 'c':
            CN_TRY(make_union(b, xml_name_start, 16, xml_name_more, 5, node));
            return set_negated(b, *node, upper);
        default: return fail(b, "illegal escape in a regular expression");
        }
    }
    if ((b->flags & P_UNICODE_CLASS) && (lower == 'd' || lower == 's' || lower == 'w')) {
        if (lower == 'd') return make_prop(b, prop_value(PROP_CAT, category_mask((const uint8_t *)"Nd", 2)), upper, node);
        if (lower == 's') return make_prop(b, prop_value(PROP_SPACE, 0), upper, node);
        uint64_t items[3];
        uint32_t mask = category_mask((const uint8_t *)"M", 1) | category_mask((const uint8_t *)"Nd", 2) |
                        category_mask((const uint8_t *)"Pc", 2);
        CN_TRY(make_prop(b, prop_value(PROP_ALPHABETIC, 0), false, &items[0]));
        CN_TRY(make_prop(b, prop_value(PROP_CAT, mask), false, &items[1]));
        CN_TRY(make_range(b, 0x200c, 0x200d, &items[2]));
        CN_TRY(union_items(b, items, 3, node));
        return set_negated(b, *node, upper);
    }
    switch (lower) {
    case 'd': CN_TRY(make_union(b, java_digit, 1, nullptr, 0, node)); break;
    case 'w': CN_TRY(make_union(b, java_word, 4, nullptr, 0, node)); break;
    case 's': CN_TRY(make_union(b, java_space, 2, nullptr, 0, node)); break;
    case 'h': CN_TRY(make_union(b, java_hspace, 9, nullptr, 0, node)); break;
    case 'v': CN_TRY(make_union(b, java_vspace, 3, nullptr, 0, node)); break;
    default: return fail(b, "illegal escape in a regular expression");
    }
    return set_negated(b, *node, upper);
}

static cn_status wrap_set(struct rx_build *b, uint64_t root, uint64_t *atom)
{
    struct rx_node uni;
    CN_TRY(node_get(b, root, &uni));
    struct rx_node set = leaf(N_SET, 1, 1);
    set.flags = uni.flags & NF_NEG;
    if (b->flags & P_CI) set.flags |= NF_CI;
    if (b->flags & P_UNICODE) set.flags |= NF_UNICODE;
    set.child = root;
    uni.flags &= (uint8_t)~NF_NEG;
    CN_TRY(node_put(b, root, &uni));
    return node_new(b, &set, atom);
}

static cn_status read_name(struct rx_build *b, uint32_t close, uint64_t *at, uint32_t *len)
{
    *at = b->n_name_bytes;
    uint32_t n = 0;
    while (!b->end && b->cp != close) {
        if (!is_alnum(b->cp) || (n == 0 && is_digit(b->cp))) return fail(b, "illegal group name");
        uint8_t byte = (uint8_t)b->cp;
        CN_TRY(pc_array_set(&b->name_bytes, b->n_name_bytes++, &byte));
        n++;
        CN_TRY(advance(b));
    }
    if (b->end || n == 0) return fail(b, "illegal group name");
    CN_TRY(advance(b));
    *len = n;
    return CN_OK;
}

static cn_status names_same(struct rx_build *b, uint64_t a, uint64_t c, uint32_t len, bool *same)
{
    *same = true;
    for (uint32_t i = 0; *same && i < len; i++) {
        uint8_t x = 0, y = 0;
        CN_TRY(pc_array_get(&b->name_bytes, a + i, &x));
        CN_TRY(pc_array_get(&b->name_bytes, c + i, &y));
        *same = x == y;
    }
    return CN_OK;
}

static cn_status name_group(struct rx_build *b, uint64_t at, uint32_t len, uint32_t *group, bool *found)
{
    *found = false;
    for (uint64_t i = 0; i < b->n_names && !*found; i++) {
        struct rx_name entry;
        CN_TRY(pc_array_get(&b->names, i, &entry));
        if (entry.len != len) continue;
        bool same = false;
        CN_TRY(names_same(b, entry.at, at, len, &same));
        if (same) {
            *group = entry.group;
            *found = true;
        }
    }
    return CN_OK;
}

static cn_status name_define(struct rx_build *b, uint64_t at, uint32_t len, uint32_t group)
{
    uint32_t existing = 0;
    bool found = false;
    CN_TRY(name_group(b, at, len, &existing, &found));
    if (found) return fail(b, "duplicate group name");
    struct rx_name entry = {.at = at, .len = len, .group = group};
    return pc_array_set(&b->names, b->n_names++, &entry);
}

static cn_status atom_append(struct rx_build *b, uint64_t node)
{
    struct rx_frame top;
    CN_TRY(frame_get(b, b->depth - 1, &top));
    top.cat_prev = top.cat_tail;
    CN_TRY(list_append(b, &top.cat_head, &top.cat_tail, node));
    CN_TRY(frame_put(b, b->depth - 1, &top));
    b->just_quantified = false;
    return CN_OK;
}

static cn_status replace_last(struct rx_build *b, uint64_t node)
{
    struct rx_frame top;
    CN_TRY(frame_get(b, b->depth - 1, &top));
    if (top.cat_prev != 0) {
        struct rx_node prev;
        CN_TRY(node_get(b, top.cat_prev, &prev));
        prev.next = node;
        CN_TRY(node_put(b, top.cat_prev, &prev));
    } else {
        top.cat_head = node;
    }
    top.cat_tail = node;
    return frame_put(b, b->depth - 1, &top);
}

static cn_status literal(struct rx_build *b, uint32_t c)
{
    struct rx_node n = leaf(N_CHAR, 1, 1);
    n.val = c;
    if (b->flags & P_CI) n.flags |= NF_CI;
    if (b->flags & P_UNICODE) n.flags |= NF_UNICODE;
    uint64_t node = 0;
    CN_TRY(node_new(b, &n, &node));
    return atom_append(b, node);
}

static cn_status concat_of(struct rx_build *b, uint64_t head, uint64_t *node)
{
    struct rx_node n = leaf(N_CONCAT, 0, 0);
    n.child = head;
    CN_TRY(list_lengths(b, head, false, &n.min_len, &n.max_len));
    return node_new(b, &n, node);
}

static cn_status body_of(struct rx_build *b, const struct rx_frame *f, uint64_t *body)
{
    uint64_t concat = 0;
    CN_TRY(concat_of(b, f->cat_head, &concat));
    if (f->alt_head == 0) {
        *body = concat;
        return CN_OK;
    }
    uint64_t alts = f->alt_head, alt_tail = f->alt_tail;
    CN_TRY(list_append(b, &alts, &alt_tail, concat));
    struct rx_node n = leaf(N_ALT, 0, 0);
    n.child = alts;
    CN_TRY(list_lengths(b, alts, true, &n.min_len, &n.max_len));
    return node_new(b, &n, body);
}

static cn_status bar(struct rx_build *b)
{
    struct rx_frame top;
    CN_TRY(frame_get(b, b->depth - 1, &top));
    uint64_t concat = 0;
    CN_TRY(concat_of(b, top.cat_head, &concat));
    CN_TRY(list_append(b, &top.alt_head, &top.alt_tail, concat));
    top.cat_head = top.cat_tail = top.cat_prev = 0;
    CN_TRY(frame_put(b, b->depth - 1, &top));
    b->just_quantified = false;
    return advance(b);
}

static cn_status braces(struct rx_build *b, uint32_t *min, uint32_t *max)
{
    CN_TRY(advance(b));
    uint64_t v = 0;
    uint32_t digits = 0;
    while (!b->end && is_digit(b->cp)) {
        v = v * 10 + (b->cp - '0');
        if (v >= REP_INF) return fail(b, "illegal repetition range");
        digits++;
        CN_TRY(advance(b));
    }
    if (digits == 0) return fail(b, "illegal repetition");
    *min = (uint32_t)v;
    *max = *min;
    if (!b->end && b->cp == ',') {
        CN_TRY(advance(b));
        *max = REP_INF;
        if (!b->end && is_digit(b->cp)) {
            v = 0;
            while (!b->end && is_digit(b->cp)) {
                v = v * 10 + (b->cp - '0');
                if (v >= REP_INF) return fail(b, "illegal repetition range");
                CN_TRY(advance(b));
            }
            *max = (uint32_t)v;
        }
    }
    if (b->end || b->cp != '}') return fail(b, "illegal repetition");
    if (*max != REP_INF && *min > *max) return fail(b, "illegal repetition range");
    return advance(b);
}

static cn_status quantify(struct rx_build *b, uint32_t min, uint32_t max)
{
    struct rx_frame top;
    CN_TRY(frame_get(b, b->depth - 1, &top));
    if (top.cat_tail == 0) return fail(b, "dangling meta character in a repetition");
    uint64_t last = top.cat_tail;
    struct rx_node child;
    CN_TRY(node_get(b, last, &child));
    bool lazy = false, possessive = false;
    if (!b->end && b->cp == '?') {
        lazy = true;
        CN_TRY(advance(b));
    } else if (!b->end && b->cp == '+' && b->dialect == EXEC_REGEX_JAVA) {
        possessive = true;
        CN_TRY(advance(b));
    }
    struct rx_node rep = leaf(N_REP, 0, 0);
    rep.child = last;
    rep.min = min;
    rep.max = max;
    if (lazy) rep.flags = NF_LAZY;
    rep.min_len = sat_mul(child.min_len, min);
    rep.max_len = max == REP_INF ? (child.max_len == 0 ? 0 : UINT64_MAX) : sat_mul(child.max_len, max);
    uint64_t node = 0;
    CN_TRY(node_new(b, &rep, &node));
    if (possessive) {
        struct rx_node look = leaf(N_LOOK, 0, 0);
        look.val = RXL_ATOMIC;
        look.child = node;
        node = 0;
        CN_TRY(node_new(b, &look, &node));
        b->look = true;
    }
    CN_TRY(replace_last(b, node));
    b->just_quantified = true;
    return CN_OK;
}

static cn_status backref(struct rx_build *b, uint32_t group, uint64_t *node)
{
    struct rx_node n = leaf(N_BACKREF, 0, UINT64_MAX);
    n.group = group;
    if (b->flags & P_CI) n.flags |= NF_CI;
    if (b->flags & P_UNICODE) n.flags |= NF_UNICODE;
    if (b->dialect == EXEC_REGEX_XPATH) n.flags |= NF_UNSET_EMPTY;
    if (group > b->max_ref) b->max_ref = group;
    b->backref = true;
    return node_new(b, &n, node);
}

static cn_status assertion(struct rx_build *b, uint64_t kind, uint64_t *node)
{
    struct rx_node n = leaf(N_ASSERT, 0, 0);
    n.val = kind;
    return node_new(b, &n, node);
}

static cn_status linebreak(struct rx_build *b, uint64_t *node)
{
    uint64_t cr = 0, lf = 0, head = 0, tail = 0;
    struct rx_node ch = leaf(N_CHAR, 1, 1);
    ch.val = '\r';
    CN_TRY(node_new(b, &ch, &cr));
    ch.val = '\n';
    CN_TRY(node_new(b, &ch, &lf));
    CN_TRY(list_append(b, &head, &tail, cr));
    CN_TRY(list_append(b, &head, &tail, lf));
    uint64_t crlf = 0, set_root = 0, set = 0, alts = 0, alt_tail = 0, alt = 0;
    CN_TRY(concat_of(b, head, &crlf));
    CN_TRY(make_union(b, java_vspace, 3, nullptr, 0, &set_root));
    CN_TRY(wrap_set(b, set_root, &set));
    CN_TRY(list_append(b, &alts, &alt_tail, crlf));
    CN_TRY(list_append(b, &alts, &alt_tail, set));
    struct rx_node a = leaf(N_ALT, 1, 1);
    a.child = alts;
    CN_TRY(node_new(b, &a, &alt));
    struct rx_node look = leaf(N_LOOK, 0, 0);
    look.val = RXL_ATOMIC;
    look.child = alt;
    b->look = true;
    return node_new(b, &look, node);
}

static bool is_xpath_meta(uint32_t c)
{
    static const char metas[] = ".\\?*+{}()|[]^$-";
    for (size_t i = 0; i + 1 < sizeof metas; i++)
        if (metas[i] == (char)c && c < 0x80) return true;
    return false;
}

static cn_status escape(struct rx_build *b, bool in_class, uint8_t *kind, uint64_t *value, uint64_t *node)
{
    bool java = b->dialect == EXEC_REGEX_JAVA;
    *kind = ESC_NONE;
    *value = 0;
    if (b->end) return fail(b, "trailing backslash");
    uint32_t c = b->cp;
    CN_TRY(advance(b));
    *kind = ESC_CHAR;
    *value = c;
    switch (c) {
    case 'd':
    case 'D':
    case 's':
    case 'S':
    case 'w':
    case 'W':
        CN_TRY(predefined(b, c, node));
        *kind = ESC_CLASS;
        return CN_OK;
    case 'h':
    case 'H':
    case 'v':
    case 'V':
        if (!java) return fail(b, "illegal escape in an XPath pattern");
        CN_TRY(predefined(b, c, node));
        *kind = ESC_CLASS;
        return CN_OK;
    case 'i':
    case 'I':
        if (java) return fail(b, "illegal escape in a Java pattern");
        CN_TRY(predefined(b, c, node));
        *kind = ESC_CLASS;
        return CN_OK;
    case 'C':
        if (java) return fail(b, "illegal escape in a Java pattern");
        CN_TRY(predefined(b, 'C', node));
        *kind = ESC_CLASS;
        return CN_OK;
    case 'p':
    case 'P':
        CN_TRY(read_property(b, c == 'P', node));
        *kind = ESC_CLASS;
        return CN_OK;
    case 't': *value = 9; return CN_OK;
    case 'n': *value = 10; return CN_OK;
    case 'r': *value = 13; return CN_OK;
    case 'f':
    case 'a':
    case 'e':
        if (!java) return fail(b, "illegal escape in an XPath pattern");
        *value = c == 'f' ? 12 : c == 'a' ? 7 : 27;
        return CN_OK;
    case 'c':
        if (!java) {
            CN_TRY(predefined(b, c, node));
            *kind = ESC_CLASS;
            return CN_OK;
        }
        if (b->end) return fail(b, "illegal control escape");
        *value = b->cp ^ 64u;
        return advance(b);
    case '0': {
        if (!java) return fail(b, "illegal escape in an XPath pattern");
        int first = b->end ? -1 : digit_value(b->cp, 8);
        if (first < 0) return fail(b, "illegal octal escape sequence");
        uint32_t v = (uint32_t)first;
        CN_TRY(advance(b));
        int second = b->end ? -1 : digit_value(b->cp, 8);
        if (second >= 0) {
            v = v * 8 + (uint32_t)second;
            CN_TRY(advance(b));
            int third = b->end ? -1 : digit_value(b->cp, 8);
            if (third >= 0 && first <= 3) {
                v = v * 8 + (uint32_t)third;
                CN_TRY(advance(b));
            }
        }
        *value = v;
        return CN_OK;
    }
    case 'x': {
        if (!java) return fail(b, "illegal escape in an XPath pattern");
        uint32_t v = 0;
        CN_TRY(read_hex(b, 2, !b->end && b->cp == '{', &v));
        *value = v;
        return CN_OK;
    }
    case 'u': {
        if (!java) return fail(b, "illegal escape in an XPath pattern");
        uint32_t v = 0;
        CN_TRY(read_hex(b, 4, false, &v));
        if (v >= 0xD800 && v <= 0xDBFF && !b->end && b->cp == '\\') {
            uint32_t next = 0;
            bool next_end = false;
            CN_TRY(peek_next(b, &next, &next_end));
            if (!next_end && next == 'u') {
                CN_TRY(advance(b));
                CN_TRY(advance(b));
                uint32_t low = 0;
                CN_TRY(read_hex(b, 4, false, &low));
                if (low >= 0xDC00 && low <= 0xDFFF)
                    v = 0x10000 + ((v - 0xD800) << 10) + (low - 0xDC00);
                else
                    return fail(b, "illegal surrogate escape");
            }
        }
        *value = v;
        return CN_OK;
    }
    case 'b':
    case 'B':
        if (in_class) return fail(b, "illegal escape in a character class");
        CN_TRY(assertion(b, (c == 'b' ? RXA_WORD : RXA_NOT_WORD) | ((b->flags & P_UNICODE_CLASS) ? RXA_UNICODE : 0),
                         node));
        *kind = ESC_ATOM;
        return CN_OK;
    case 'A':
    case 'z':
    case 'Z':
        if (in_class) return fail(b, "illegal escape in a character class");
        CN_TRY(assertion(b, c == 'A' ? RXA_BEGIN : c == 'z' ? RXA_END : RXA_END_FINAL, node));
        *kind = ESC_ATOM;
        return CN_OK;
    case 'G':
        if (!java || in_class) return fail(b, "illegal escape in a regular expression");
        CN_TRY(assertion(b, RXA_FROM, node));
        *kind = ESC_ATOM;
        return CN_OK;
    case 'Q':
        if (!java || in_class) return fail(b, "illegal escape in a regular expression");
        b->flags |= P_QUOTING;
        *kind = ESC_NONE;
        return CN_OK;
    case 'E':
        if (!java) return fail(b, "illegal escape in an XPath pattern");
        *kind = ESC_NONE;
        return CN_OK;
    case 'R':
        if (!java || in_class) return fail(b, "illegal escape in a regular expression");
        CN_TRY(linebreak(b, node));
        *kind = ESC_ATOM;
        return CN_OK;
    case 'k': {
        if (!java || in_class) return fail(b, "illegal escape in a regular expression");
        if (b->end || b->cp != '<') return fail(b, "\\k is not followed by a group name in angle brackets");
        CN_TRY(advance(b));
        uint64_t at = 0;
        uint32_t len = 0, group = 0;
        bool found = false;
        CN_TRY(read_name(b, '>', &at, &len));
        CN_TRY(name_group(b, at, len, &group, &found));
        if (!found) return fail(b, "named capturing group does not exist");
        CN_TRY(backref(b, group, node));
        *kind = ESC_ATOM;
        return CN_OK;
    }
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9': {
        if (in_class) return fail(b, "illegal escape in a character class");
        uint32_t group = c - '0';
        if (java) {
            while (!b->end && is_digit(b->cp) && group * 10 + (b->cp - '0') <= b->n_groups) {
                group = group * 10 + (b->cp - '0');
                CN_TRY(advance(b));
            }
        }
        CN_TRY(backref(b, group, node));
        *kind = ESC_ATOM;
        return CN_OK;
    }
    default:
        if (java) {
            if (is_alnum(c)) return fail(b, "illegal escape in a regular expression");
            return CN_OK;
        }
        if (!is_xpath_meta(c)) return fail(b, "illegal escape in an XPath pattern");
        return CN_OK;
    }
}

static cn_status class_close(struct rx_build *b, struct rx_cframe *cf, uint64_t *idx)
{
    uint8_t kind = cf->and_head != 0 ? C_AND : C_UNION;
    uint64_t child = 0;
    if (kind == C_AND) {
        if (cf->uni_head != 0) {
            uint64_t operand = 0;
            CN_TRY(list_node(b, C_UNION, cf->uni_head, &operand));
            CN_TRY(list_append(b, &cf->and_head, &cf->and_tail, operand));
        }
        child = cf->and_head;
    } else {
        if (cf->uni_head == 0) return fail(b, "empty character class");
        child = cf->uni_head;
    }
    struct rx_node node = leaf(kind, 1, 1);
    node.child = child;
    if (cf->neg || cf->subtract) node.flags = NF_NEG;
    return node_new(b, &node, idx);
}

static cn_status parse_class(struct rx_build *b, uint64_t *root)
{
    uint64_t base = b->n_cframes;
    struct rx_cframe open = {.first = 1};
    CN_TRY(cframe_put(b, b->n_cframes++, &open));
    CN_TRY(advance(b));
    if (!b->end && b->cp == '^') {
        open.neg = 1;
        CN_TRY(cframe_put(b, base, &open));
        CN_TRY(advance(b));
    }
    bool java = b->dialect == EXEC_REGEX_JAVA;
    while (b->n_cframes > base) {
        if (b->end) return fail(b, "unclosed character class");
        uint64_t top = b->n_cframes - 1;
        struct rx_cframe cf;
        CN_TRY(cframe_get(b, top, &cf));
        uint32_t c = b->cp;
        if (c == ']' && !(cf.first && java)) {
            uint64_t idx = 0;
            CN_TRY(class_close(b, &cf, &idx));
            b->n_cframes = top;
            if (top == base) {
                *root = idx;
                return advance(b);
            }
            struct rx_cframe parent;
            CN_TRY(cframe_get(b, top - 1, &parent));
            parent.first = 0;
            if (cf.subtract)
                CN_TRY(list_append(b, &parent.and_head, &parent.and_tail, idx));
            else
                CN_TRY(list_append(b, &parent.uni_head, &parent.uni_tail, idx));
            CN_TRY(cframe_put(b, top - 1, &parent));
            CN_TRY(advance(b));
            continue;
        }
        if (c == '[' && java) {
            cf.first = 0;
            CN_TRY(cframe_put(b, top, &cf));
            struct rx_cframe nested = {.first = 1};
            CN_TRY(advance(b));
            if (!b->end && b->cp == '^') {
                nested.neg = 1;
                CN_TRY(advance(b));
            }
            CN_TRY(cframe_put(b, b->n_cframes++, &nested));
            continue;
        }
        if (c == '&' && java) {
            uint32_t next = 0;
            bool next_end = false;
            CN_TRY(peek_next(b, &next, &next_end));
            if (!next_end && next == '&') {
                CN_TRY(advance(b));
                CN_TRY(advance(b));
                if (cf.uni_head == 0) return fail(b, "empty operand of an intersection");
                uint64_t operand = 0;
                CN_TRY(list_node(b, C_UNION, cf.uni_head, &operand));
                CN_TRY(list_append(b, &cf.and_head, &cf.and_tail, operand));
                cf.uni_head = cf.uni_tail = 0;
                cf.first = 0;
                CN_TRY(cframe_put(b, top, &cf));
                continue;
            }
        }
        if (c == '-' && !java) {
            uint32_t next = 0;
            bool next_end = false;
            CN_TRY(peek_next(b, &next, &next_end));
            if (!next_end && next == '[') {
                if (cf.uni_head == 0) return fail(b, "empty operand of a subtraction");
                uint64_t operand = 0;
                CN_TRY(list_node(b, C_UNION, cf.uni_head, &operand));
                CN_TRY(list_append(b, &cf.and_head, &cf.and_tail, operand));
                cf.uni_head = cf.uni_tail = 0;
                cf.subtracted = 1;
                cf.first = 0;
                CN_TRY(cframe_put(b, top, &cf));
                CN_TRY(advance(b));
                CN_TRY(advance(b));
                struct rx_cframe nested = {.first = 1, .subtract = 1};
                CN_TRY(cframe_put(b, b->n_cframes++, &nested));
                continue;
            }
        }
        if (cf.subtracted) return fail(b, "a subtraction must be the last item of a character class");
        uint32_t lo = 0;
        if (c == '\\') {
            CN_TRY(advance(b));
            uint8_t kind = 0;
            uint64_t value = 0, node = 0;
            CN_TRY(escape(b, true, &kind, &value, &node));
            if (kind == ESC_CLASS) {
                CN_TRY(list_append(b, &cf.uni_head, &cf.uni_tail, node));
                cf.first = 0;
                CN_TRY(cframe_put(b, top, &cf));
                continue;
            }
            if (kind != ESC_CHAR) return fail(b, "illegal escape in a character class");
            lo = (uint32_t)value;
        } else {
            lo = c;
            CN_TRY(advance(b));
        }
        uint32_t hi = lo;
        bool range = false;
        if (!b->end && b->cp == '-') {
            uint32_t next = 0;
            bool next_end = false;
            CN_TRY(peek_next(b, &next, &next_end));
            range = !next_end && next != ']' && next != '[';
        }
        if (range) {
            CN_TRY(advance(b));
            if (b->cp == '\\') {
                CN_TRY(advance(b));
                uint8_t kind = 0;
                uint64_t value = 0, node = 0;
                CN_TRY(escape(b, true, &kind, &value, &node));
                if (kind != ESC_CHAR) return fail(b, "illegal character range");
                hi = (uint32_t)value;
            } else {
                hi = b->cp;
                CN_TRY(advance(b));
            }
            if (hi < lo) return fail(b, "illegal character range");
        }
        uint64_t item = 0;
        CN_TRY(make_range(b, lo, hi, &item));
        CN_TRY(list_append(b, &cf.uni_head, &cf.uni_tail, item));
        cf.first = 0;
        CN_TRY(cframe_put(b, top, &cf));
    }
    return fail(b, "unclosed character class");
}

static cn_status open_group(struct rx_build *b)
{
    bool java = b->dialect == EXEC_REGEX_JAVA;
    CN_TRY(advance(b));
    if (b->end || b->cp != '?') {
        uint32_t group = ++b->n_groups;
        return frame_push(b, N_GROUP, group, 0);
    }
    if (!java) return fail(b, "an XPath pattern has no group extensions");
    CN_TRY(advance(b));
    if (b->end) return fail(b, "unknown group type");
    uint32_t c = b->cp;
    if (c == ':') {
        CN_TRY(advance(b));
        return frame_push(b, N_GROUP, 0, 0);
    }
    if (c == '=' || c == '!') {
        CN_TRY(advance(b));
        b->look = true;
        return frame_push(b, N_LOOK, 0, c == '=' ? RXL_AHEAD : RXL_NOT_AHEAD);
    }
    if (c == '>') {
        CN_TRY(advance(b));
        b->look = true;
        return frame_push(b, N_LOOK, 0, RXL_ATOMIC);
    }
    if (c == '<') {
        CN_TRY(advance(b));
        if (!b->end && (b->cp == '=' || b->cp == '!')) {
            uint8_t kind = b->cp == '=' ? RXL_BEHIND : RXL_NOT_BEHIND;
            CN_TRY(advance(b));
            b->look = true;
            return frame_push(b, N_LOOK, 0, kind);
        }
        uint64_t at = 0;
        uint32_t len = 0;
        CN_TRY(read_name(b, '>', &at, &len));
        uint32_t group = ++b->n_groups;
        CN_TRY(name_define(b, at, len, group));
        return frame_push(b, N_GROUP, group, 0);
    }
    uint32_t flags = b->flags;
    bool on = true;
    while (!b->end && b->cp != ':' && b->cp != ')') {
        uint32_t bit = 0;
        switch (b->cp) {
        case '-': on = false; break;
        case 'i': bit = P_CI; break;
        case 'm': bit = P_MULTI; break;
        case 's': bit = P_DOTALL; break;
        case 'x': bit = P_COMMENTS; break;
        case 'd': bit = P_UNIX; break;
        case 'u': bit = P_UNICODE; break;
        case 'U': bit = P_UNICODE_CLASS | P_UNICODE; break;
        default: return fail(b, "unknown inline modifier");
        }
        if (bit != 0) flags = on ? (flags | bit) : (flags & ~bit);
        CN_TRY(advance(b));
    }
    if (b->end) return fail(b, "unknown group type");
    if (b->cp == ':') {
        CN_TRY(advance(b));
        CN_TRY(frame_push(b, N_GROUP, 0, 0));
        b->flags = flags;
        return CN_OK;
    }
    CN_TRY(advance(b));
    b->flags = flags;
    return CN_OK;
}

static cn_status close_group(struct rx_build *b)
{
    if (b->depth <= 1) return fail(b, "unmatched closing parenthesis");
    struct rx_frame f;
    CN_TRY(frame_get(b, b->depth - 1, &f));
    uint64_t body = 0;
    CN_TRY(body_of(b, &f, &body));
    b->depth--;
    b->flags = f.saved_flags;
    uint64_t node = body;
    if (f.kind == N_GROUP && f.group != 0) {
        struct rx_node g = leaf(N_GROUP, 0, 0);
        struct rx_node inner;
        CN_TRY(node_get(b, body, &inner));
        g.group = f.group;
        g.child = body;
        g.min_len = inner.min_len;
        g.max_len = inner.max_len;
        CN_TRY(node_new(b, &g, &node));
    } else if (f.kind == N_LOOK) {
        struct rx_node look = leaf(N_LOOK, 0, 0);
        look.val = f.look;
        look.child = body;
        CN_TRY(node_new(b, &look, &node));
    }
    CN_TRY(advance(b));
    return atom_append(b, node);
}

static bool is_space(uint32_t c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == 0x0B;
}

static cn_status dot(struct rx_build *b, uint64_t *node)
{
    bool dotall = (b->flags & P_DOTALL) != 0;
    uint64_t uni = 0;
    if (dotall)
        CN_TRY(make_union(b, any_char, 1, nullptr, 0, &uni));
    else if (b->dialect == EXEC_REGEX_XPATH)
        CN_TRY(make_union(b, xpath_line_terms, 2, nullptr, 0, &uni));
    else if (b->flags & P_UNIX)
        CN_TRY(make_union(b, line_term_unix, 1, nullptr, 0, &uni));
    else
        CN_TRY(make_union(b, line_terms, 4, nullptr, 0, &uni));
    CN_TRY(wrap_set(b, uni, node));
    return dotall ? CN_OK : set_negated(b, *node, true);
}

static cn_status parse_all(struct rx_build *b)
{
    CN_TRY(frame_push(b, N_CONCAT, 0, 0));
    CN_TRY(advance(b));
    while (!b->end) {
        uint32_t c = b->cp;
        if (b->flags & P_QUOTE) {
            CN_TRY(literal(b, c));
            CN_TRY(advance(b));
            continue;
        }
        if (b->flags & P_QUOTING) {
            uint32_t next = 0;
            bool next_end = false;
            if (c == '\\') {
                CN_TRY(peek_next(b, &next, &next_end));
                if (!next_end && next == 'E') {
                    CN_TRY(advance(b));
                    CN_TRY(advance(b));
                    b->flags &= ~P_QUOTING;
                    continue;
                }
            }
            CN_TRY(literal(b, c));
            CN_TRY(advance(b));
            continue;
        }
        if ((b->flags & P_COMMENTS) && is_space(c)) {
            CN_TRY(advance(b));
            continue;
        }
        if ((b->flags & P_COMMENTS) && c == '#') {
            while (!b->end && b->cp != '\n') CN_TRY(advance(b));
            continue;
        }
        switch (c) {
        case '|': CN_TRY(bar(b)); break;
        case '(': CN_TRY(open_group(b)); break;
        case ')': CN_TRY(close_group(b)); break;
        case '[': {
            uint64_t root = 0, atom = 0;
            CN_TRY(parse_class(b, &root));
            CN_TRY(wrap_set(b, root, &atom));
            CN_TRY(atom_append(b, atom));
            break;
        }
        case '.': {
            uint64_t node = 0;
            CN_TRY(dot(b, &node));
            CN_TRY(atom_append(b, node));
            CN_TRY(advance(b));
            break;
        }
        case '^':
        case '$': {
            bool multi = (b->flags & P_MULTI) != 0;
            uint64_t kind = 0;
            if (b->dialect == EXEC_REGEX_XPATH) {
                kind = c == '^' ? (multi ? RXA_XPATH_LINE_BEGIN : RXA_BEGIN) : (multi ? RXA_XPATH_LINE_END : RXA_END);
            } else if (c == '^') {
                kind = multi ? RXA_LINE_BEGIN : RXA_BEGIN;
            } else {
                kind = multi ? RXA_LINE_END : RXA_END_FINAL;
            }
            if (b->dialect == EXEC_REGEX_JAVA && (b->flags & P_UNIX)) kind |= RXA_UNIX;
            uint64_t node = 0;
            CN_TRY(assertion(b, kind, &node));
            CN_TRY(atom_append(b, node));
            CN_TRY(advance(b));
            break;
        }
        case '*':
        case '+':
        case '?':
            if (b->just_quantified) return fail(b, "dangling meta character in a repetition");
            CN_TRY(advance(b));
            if (c == '?')
                CN_TRY(quantify(b, 0, 1));
            else
                CN_TRY(quantify(b, c == '+' ? 1 : 0, REP_INF));
            break;
        case '{': {
            uint32_t min = 0, max = 0;
            CN_TRY(braces(b, &min, &max));
            CN_TRY(quantify(b, min, max));
            break;
        }
        case '\\': {
            CN_TRY(advance(b));
            uint8_t kind = 0;
            uint64_t value = 0, node = 0;
            CN_TRY(escape(b, false, &kind, &value, &node));
            if (kind == ESC_CHAR) {
                CN_TRY(literal(b, (uint32_t)value));
            } else if (kind == ESC_CLASS) {
                uint64_t atom = 0;
                CN_TRY(wrap_set(b, node, &atom));
                CN_TRY(atom_append(b, atom));
            } else if (kind == ESC_ATOM) {
                CN_TRY(atom_append(b, node));
            }
            break;
        }
        default:
            CN_TRY(literal(b, c));
            CN_TRY(advance(b));
            break;
        }
    }
    if (b->depth != 1) return fail(b, "unclosed group");
    struct rx_frame top;
    CN_TRY(frame_get(b, 0, &top));
    CN_TRY(body_of(b, &top, &b->root));
    if (b->max_ref > b->n_groups) return fail(b, "reference to a group that does not exist");
    return CN_OK;
}

static cn_status xpath_flags(struct rx_build *b, const struct fn_text *flags)
{
    if (flags == nullptr) return CN_OK;
    struct fn_cps cps;
    uint32_t c = 0, len = 0;
    fn_cps_open(&cps, flags, 0);
    cn_status status = CN_OK;
    while ((status = fn_cps_next(&cps, &c, &len)) == CN_OK) {
        switch (c) {
        case 's': b->flags |= P_DOTALL; break;
        case 'm': b->flags |= P_MULTI; break;
        case 'i': b->flags |= P_CI | P_UNICODE; break;
        case 'x': b->flags |= P_COMMENTS; break;
        case 'q': b->flags |= P_QUOTE; break;
        default: return fail(b, "invalid regular expression flag");
        }
    }
    return status == CN_EOF ? CN_OK : status;
}

static cn_status emit(struct rx_build *b, struct rx_insn *insn, uint64_t *pc)
{
    *pc = b->rx->n_code;
    CN_TRY(rx_vec_set(&b->rx->code, *pc, insn));
    b->rx->n_code++;
    return CN_OK;
}

static cn_status emit_seq(struct rx_build *b, struct rx_insn *insn, uint64_t *pc)
{
    insn->x = b->rx->n_code + 1;
    return emit(b, insn, pc);
}

static cn_status insn_get(struct rx_build *b, uint64_t pc, struct rx_insn *insn)
{
    return rx_vec_get(&b->rx->code, pc, insn);
}

static cn_status insn_put(struct rx_build *b, uint64_t pc, const struct rx_insn *insn)
{
    return rx_vec_set(&b->rx->code, pc, insn);
}

static cn_status emit_split(struct rx_build *b, bool lazy, uint64_t chain, uint64_t *pc)
{
    struct rx_insn in = {.op = RX_SPLIT, .z = chain};
    uint64_t body = b->rx->n_code + 1;
    if (lazy) {
        in.flags |= RXF_LAZY;
        in.y = body;
    } else {
        in.x = body;
    }
    if (b->look_depth > 0 || b->guard_depth > 0) in.flags |= RXF_NOMEMO;
    return emit(b, &in, pc);
}

static cn_status patch_exits(struct rx_build *b, uint64_t head, uint64_t target)
{
    for (uint64_t pc = head; pc != 0;) {
        struct rx_insn in;
        CN_TRY(insn_get(b, pc, &in));
        uint64_t next = in.z;
        if (in.flags & RXF_LAZY)
            in.x = target;
        else
            in.y = target;
        in.z = 0;
        CN_TRY(insn_put(b, pc, &in));
        pc = next;
    }
    return CN_OK;
}

static cn_status patch_jumps(struct rx_build *b, uint64_t head, uint64_t target)
{
    for (uint64_t pc = head; pc != 0;) {
        struct rx_insn in;
        CN_TRY(insn_get(b, pc, &in));
        uint64_t next = in.x;
        in.x = target;
        CN_TRY(insn_put(b, pc, &in));
        pc = next;
    }
    return CN_OK;
}

static cn_status cls_emit(struct rx_build *b, uint8_t kind, uint32_t a, uint32_t bb)
{
    struct rx_cls_op op = {.kind = kind, .a = a, .b = bb};
    CN_TRY(rx_vec_set(&b->rx->cls, b->rx->n_cls, &op));
    b->rx->n_cls++;
    return CN_OK;
}

static cn_status sift(struct rx_build *b, uint64_t base, uint64_t root, uint64_t n)
{
    for (;;) {
        uint64_t child = 2 * root + 1;
        if (child >= n) return CN_OK;
        struct rx_range a, c, r;
        CN_TRY(rx_vec_get(&b->rx->ranges, base + child, &a));
        if (child + 1 < n) {
            CN_TRY(rx_vec_get(&b->rx->ranges, base + child + 1, &c));
            if (c.lo > a.lo) {
                child++;
                a = c;
            }
        }
        CN_TRY(rx_vec_get(&b->rx->ranges, base + root, &r));
        if (r.lo >= a.lo) return CN_OK;
        CN_TRY(rx_vec_set(&b->rx->ranges, base + root, &a));
        CN_TRY(rx_vec_set(&b->rx->ranges, base + child, &r));
        root = child;
    }
}

static cn_status ranges_sort_merge(struct rx_build *b, uint64_t base, uint64_t n, uint64_t *merged)
{
    for (uint64_t i = n / 2; i-- > 0;) CN_TRY(sift(b, base, i, n));
    for (uint64_t end = n; end > 1; end--) {
        struct rx_range top, last;
        CN_TRY(rx_vec_get(&b->rx->ranges, base, &top));
        CN_TRY(rx_vec_get(&b->rx->ranges, base + end - 1, &last));
        CN_TRY(rx_vec_set(&b->rx->ranges, base, &last));
        CN_TRY(rx_vec_set(&b->rx->ranges, base + end - 1, &top));
        CN_TRY(sift(b, base, 0, end - 1));
    }
    uint64_t out = 0;
    bool have = false;
    struct rx_range cur = {0, 0};
    for (uint64_t i = 0; i < n; i++) {
        struct rx_range r;
        CN_TRY(rx_vec_get(&b->rx->ranges, base + i, &r));
        if (!have) {
            cur = r;
            have = true;
        } else if ((uint64_t)r.lo <= (uint64_t)cur.hi + 1) {
            if (r.hi > cur.hi) cur.hi = r.hi;
        } else {
            CN_TRY(rx_vec_set(&b->rx->ranges, base + out++, &cur));
            cur = r;
        }
    }
    if (have) CN_TRY(rx_vec_set(&b->rx->ranges, base + out++, &cur));
    *merged = out;
    return CN_OK;
}

static cn_status cls_ranges(struct rx_build *b, const struct rx_node *uni, uint64_t *items)
{
    uint64_t count = 0, first = b->rx->n_ranges;
    *items = 0;
    for (uint64_t at = uni->child; at != 0;) {
        struct rx_node item;
        CN_TRY(node_get(b, at, &item));
        if (item.kind == C_RANGE) {
            struct rx_range r = {(uint32_t)item.val, (uint32_t)item.hi};
            CN_TRY(rx_vec_set(&b->rx->ranges, first + count, &r));
            count++;
        }
        at = item.next;
    }
    if (count == 0) return CN_OK;
    uint64_t merged = 0;
    CN_TRY(ranges_sort_merge(b, first, count, &merged));
    CN_TRY(cls_emit(b, RXC_RANGES, (uint32_t)first, (uint32_t)merged));
    b->rx->n_ranges = first + merged;
    *items = 1;
    return CN_OK;
}

static cn_status cls_prop(struct rx_build *b, const struct rx_node *n)
{
    uint32_t kind = (uint32_t)(n->val >> 32), value = (uint32_t)n->val;
    uint8_t op = kind == PROP_CAT      ? RXC_CAT
                 : kind == PROP_SCRIPT ? RXC_SCRIPT
                 : kind == PROP_SPACE  ? RXC_SPACE
                 : kind == PROP_ALPHABETIC ? RXC_ALPHABETIC
                 : kind == PROP_LOWER  ? RXC_LOWERCASE
                 : kind == PROP_UPPER  ? RXC_UPPERCASE
                                       : RXC_BLOCK;
    CN_TRY(cls_emit(b, op, value, 0));
    if (n->flags & NF_NEG) CN_TRY(cls_emit(b, RXC_NOT, 0, 0));
    return CN_OK;
}

static cn_status next_operand(struct rx_build *b, const struct rx_node *parent, uint64_t after, uint64_t *out)
{
    uint64_t at = parent->child;
    if (after != 0) {
        struct rx_node n;
        CN_TRY(node_get(b, after, &n));
        at = n.next;
    }
    while (at != 0) {
        struct rx_node n;
        CN_TRY(node_get(b, at, &n));
        if (!(parent->kind == C_UNION && n.kind == C_RANGE)) break;
        at = n.next;
    }
    *out = at;
    return CN_OK;
}

static cn_status cls_compile(struct rx_build *b, uint64_t root)
{
    uint64_t base = b->n_cls_comp;
    struct rx_clsc start = {.node = root};
    CN_TRY(pc_array_set(&b->cls_comp, base, &start));
    b->n_cls_comp = base + 1;
    while (b->n_cls_comp > base) {
        uint64_t top = b->n_cls_comp - 1;
        struct rx_clsc f;
        CN_TRY(pc_array_get(&b->cls_comp, top, &f));
        struct rx_node n;
        CN_TRY(node_get(b, f.node, &n));
        if (n.kind == C_PROP) {
            CN_TRY(cls_prop(b, &n));
            b->n_cls_comp = top;
            continue;
        }
        if (!f.started) {
            f.started = 1;
            if (n.kind == C_UNION) CN_TRY(cls_ranges(b, &n, &f.items));
            CN_TRY(next_operand(b, &n, 0, &f.cur));
        } else if (f.cur != 0) {
            f.items++;
            CN_TRY(next_operand(b, &n, f.cur, &f.cur));
        }
        if (f.cur == 0) {
            if (f.items == 0) return fail(b, "empty character class");
            for (uint64_t k = 1; k < f.items; k++) CN_TRY(cls_emit(b, n.kind == C_UNION ? RXC_OR : RXC_AND, 0, 0));
            if (n.flags & NF_NEG) CN_TRY(cls_emit(b, RXC_NOT, 0, 0));
            b->n_cls_comp = top;
            continue;
        }
        CN_TRY(pc_array_set(&b->cls_comp, top, &f));
        struct rx_clsc child = {.node = f.cur};
        CN_TRY(pc_array_set(&b->cls_comp, b->n_cls_comp++, &child));
    }
    return CN_OK;
}

static cn_status compile_set(struct rx_build *b, const struct rx_node *set)
{
    uint64_t first = b->rx->n_cls, pc = 0;
    CN_TRY(cls_compile(b, set->child));
    struct rx_insn in = {.op = RX_CLASS, .z = first, .a = (uint32_t)(b->rx->n_cls - first)};
    if (set->flags & NF_CI) in.flags |= RXF_CI;
    if (set->flags & NF_UNICODE) in.flags |= RXF_CI_UNICODE;
    if (set->flags & NF_NEG) in.flags |= RXF_NEGATE;
    return emit_seq(b, &in, &pc);
}

static cn_status alt_begin(struct rx_build *b, struct rx_cc *f)
{
    struct rx_node alt;
    CN_TRY(node_get(b, f->cur, &alt));
    f->pc = 0;
    if (alt.next != 0) CN_TRY(emit_split(b, false, 0, &f->pc));
    return CN_OK;
}

static cn_status comp_get(struct rx_build *b, uint64_t idx, struct rx_cc *f)
{
    return pc_array_get(&b->comp, idx, f);
}

static cn_status comp_put(struct rx_build *b, uint64_t idx, const struct rx_cc *f)
{
    return pc_array_set(&b->comp, idx, f);
}

static cn_status compile_tree(struct rx_build *b, uint64_t root)
{
    struct rx_cc start = {.node = root};
    CN_TRY(comp_put(b, b->n_comp++, &start));
    while (b->n_comp > 0) {
        uint64_t top = b->n_comp - 1;
        struct rx_cc f;
        CN_TRY(comp_get(b, top, &f));
        struct rx_node n;
        CN_TRY(node_get(b, f.node, &n));
        uint64_t child = 0, pc = 0;
        bool done = false;
        switch (n.kind) {
        case N_CHAR: {
            struct rx_insn in = {.op = RX_CHAR, .a = (uint32_t)n.val};
            if (n.flags & NF_CI) in.flags |= RXF_CI;
            if (n.flags & NF_UNICODE) in.flags |= RXF_CI_UNICODE;
            CN_TRY(emit_seq(b, &in, &pc));
            done = true;
            break;
        }
        case N_SET:
            CN_TRY(compile_set(b, &n));
            done = true;
            break;
        case N_ASSERT: {
            struct rx_insn in = {.op = RX_ASSERT, .a = (uint32_t)n.val};
            CN_TRY(emit_seq(b, &in, &pc));
            done = true;
            break;
        }
        case N_BACKREF: {
            struct rx_insn in = {.op = RX_BACKREF, .a = n.group};
            if (n.flags & NF_CI) in.flags |= RXF_CI;
            if (n.flags & NF_UNICODE) in.flags |= RXF_CI_UNICODE;
            if (n.flags & NF_UNSET_EMPTY) in.flags |= RXF_UNSET_EMPTY;
            CN_TRY(emit_seq(b, &in, &pc));
            done = true;
            break;
        }
        case N_CONCAT:
            if (f.stage == 0) {
                f.cur = n.child;
            } else {
                struct rx_node cur;
                CN_TRY(node_get(b, f.cur, &cur));
                f.cur = cur.next;
            }
            if (f.cur == 0)
                done = true;
            else
                child = f.cur;
            f.stage = 1;
            break;
        case N_ALT:
            if (f.stage == 0) {
                f.cur = n.child;
                f.pend = 0;
                CN_TRY(alt_begin(b, &f));
                child = f.cur;
            } else {
                struct rx_node cur;
                CN_TRY(node_get(b, f.cur, &cur));
                if (cur.next == 0) {
                    CN_TRY(patch_jumps(b, f.pend, b->rx->n_code));
                    done = true;
                } else {
                    struct rx_insn jmp = {.op = RX_JMP, .x = f.pend};
                    CN_TRY(emit(b, &jmp, &f.pend));
                    struct rx_insn split;
                    CN_TRY(insn_get(b, f.pc, &split));
                    split.y = b->rx->n_code;
                    CN_TRY(insn_put(b, f.pc, &split));
                    f.cur = cur.next;
                    CN_TRY(alt_begin(b, &f));
                    child = f.cur;
                }
            }
            f.stage = 1;
            break;
        case N_GROUP:
            if (f.stage == 0) {
                struct rx_insn in = {.op = RX_SAVE, .a = (uint32_t)(2 * n.group)};
                CN_TRY(emit_seq(b, &in, &pc));
                child = n.child;
            } else {
                struct rx_insn in = {.op = RX_SAVE, .a = (uint32_t)(2 * n.group + 1)};
                CN_TRY(emit_seq(b, &in, &pc));
                done = true;
            }
            f.stage = 1;
            break;
        case N_LOOK:
            if (f.stage == 0) {
                struct rx_insn in = {.op = RX_LOOK, .a = (uint32_t)n.val, .x = b->rx->n_code + 1};
                CN_TRY(emit(b, &in, &f.pc));
                b->look_depth++;
                child = n.child;
            } else {
                struct rx_node body;
                CN_TRY(node_get(b, n.child, &body));
                struct rx_insn end = {.op = RX_LOOK_END, .x = body.min_len, .y = body.max_len, .z = f.pc};
                uint64_t e = 0;
                CN_TRY(emit(b, &end, &e));
                struct rx_insn look;
                CN_TRY(insn_get(b, f.pc, &look));
                look.y = b->rx->n_code;
                look.z = e;
                CN_TRY(insn_put(b, f.pc, &look));
                b->look_depth--;
                done = true;
            }
            f.stage = 1;
            break;
        case N_REP: {
            struct rx_node body;
            CN_TRY(node_get(b, n.child, &body));
            bool nullable = body.min_len == 0;
            bool lazy = (n.flags & NF_LAZY) != 0;
            if (f.stage == 0) {
                f.cur = 0;
                f.pend = 0;
                f.stage = 1;
            }
            if (f.stage == 1) {
                if (f.cur < n.min) {
                    f.cur++;
                    child = n.child;
                } else {
                    f.stage = n.max == REP_INF ? 2 : 4;
                }
            } else if (f.stage == 2) {
                if (nullable) b->guard_depth++;
                CN_TRY(emit_split(b, lazy, 0, &f.pc));
                f.pend = f.pc;
                if (nullable) {
                    f.reg = b->rx->n_regs++;
                    struct rx_insn mark = {.op = RX_MARK, .a = (uint32_t)f.reg};
                    CN_TRY(emit_seq(b, &mark, &pc));
                }
                f.stage = 3;
                child = n.child;
            } else if (f.stage == 3) {
                if (nullable) {
                    struct rx_insn check = {.op = RX_CHECK, .a = (uint32_t)f.reg};
                    CN_TRY(emit_seq(b, &check, &f.cur));
                }
                struct rx_insn jmp = {.op = RX_JMP, .x = f.pc};
                CN_TRY(emit(b, &jmp, &pc));
                CN_TRY(patch_exits(b, f.pend, b->rx->n_code));
                if (nullable) {
                    struct rx_insn check;
                    CN_TRY(insn_get(b, f.cur, &check));
                    check.y = b->rx->n_code;
                    CN_TRY(insn_put(b, f.cur, &check));
                }
                if (nullable) b->guard_depth--;
                done = true;
            } else {
                if (f.cur < n.max) {
                    CN_TRY(emit_split(b, lazy, f.pend, &f.pc));
                    f.pend = f.pc;
                    f.cur++;
                    child = n.child;
                } else {
                    CN_TRY(patch_exits(b, f.pend, b->rx->n_code));
                    done = true;
                }
            }
            break;
        }
        default: return CN_ERR_INTERNAL;
        }
        if (done) {
            b->n_comp = top;
            continue;
        }
        CN_TRY(comp_put(b, top, &f));
        if (child != 0) {
            struct rx_cc next = {.node = child};
            CN_TRY(comp_put(b, b->n_comp++, &next));
        }
    }
    return CN_OK;
}

static cn_status compile(struct rx_build *b)
{
    struct rx_insn save0 = {.op = RX_SAVE, .a = 0}, save1 = {.op = RX_SAVE, .a = 1}, match = {.op = RX_MATCH};
    uint64_t pc = 0;
    CN_TRY(emit_seq(b, &save0, &pc));
    CN_TRY(compile_tree(b, b->root));
    CN_TRY(emit_seq(b, &save1, &pc));
    return emit(b, &match, &pc);
}

static cn_status reach_of(struct rx_build *b, struct rx_vec *reach, uint64_t pc, bool *out)
{
    uint8_t v = 0;
    *out = false;
    if (pc >= b->rx->n_code) return CN_OK;
    CN_TRY(rx_vec_get(reach, pc, &v));
    *out = v != 0;
    return CN_OK;
}

static cn_status mark_memo(struct rx_build *b)
{
    b->rx->n_memo_rows = 0;
    if (!b->rx->backtrack) return CN_OK;
    struct rx_vec reach;
    rx_vec_open(&reach, &b->rx->mem, 1, b->rx->n_code);
    cn_status status = CN_OK;
    bool changed = true;
    while (status == CN_OK && changed) {
        changed = false;
        for (uint64_t pc = b->rx->n_code; pc-- > 0 && status == CN_OK;) {
            uint8_t have = 0;
            status = rx_vec_get(&reach, pc, &have);
            if (status != CN_OK || have) continue;
            struct rx_insn in;
            status = insn_get(b, pc, &in);
            if (status != CN_OK) break;
            bool want = in.op == RX_BACKREF, r1 = false, r2 = false;
            switch (in.op) {
            case RX_CHAR:
            case RX_CLASS:
            case RX_SAVE:
            case RX_ASSERT:
            case RX_MARK:
            case RX_JMP:
                status = reach_of(b, &reach, in.x, &r1);
                want = want || r1;
                break;
            case RX_SPLIT:
            case RX_CHECK:
            case RX_LOOK:
                status = reach_of(b, &reach, in.x, &r1);
                if (status == CN_OK) status = reach_of(b, &reach, in.y, &r2);
                want = want || r1 || r2;
                break;
            case RX_LOOK_END: {
                struct rx_insn look;
                status = insn_get(b, in.z, &look);
                if (status == CN_OK) status = reach_of(b, &reach, look.y, &r1);
                want = want || r1;
                break;
            }
            default: break;
            }
            if (status == CN_OK && want) {
                uint8_t one = 1;
                status = rx_vec_set(&reach, pc, &one);
                changed = true;
            }
        }
    }
    uint32_t rows = 0;
    for (uint64_t pc = 0; status == CN_OK && pc < b->rx->n_code; pc++) {
        struct rx_insn in;
        uint8_t reached = 0;
        status = insn_get(b, pc, &in);
        if (status == CN_OK && in.op == RX_SPLIT && !(in.flags & RXF_NOMEMO)) status = rx_vec_get(&reach, pc, &reached);
        if (status != CN_OK || in.op != RX_SPLIT || (in.flags & RXF_NOMEMO) || reached) continue;
        in.flags |= RXF_MEMO;
        in.a = rows++;
        status = insn_put(b, pc, &in);
    }
    b->rx->n_memo_rows = rows;
    rx_vec_close(&reach);
    return status;
}

static cn_status build_open(struct rx_build *b, struct exec_ctx *ctx)
{
    b->n_nodes = 1;
    CN_TRY(pc_array_open(&b->nodes, &ctx->run, sizeof(struct rx_node), 0));
    CN_TRY(pc_array_open(&b->frames, &ctx->run, sizeof(struct rx_frame), 0));
    CN_TRY(pc_array_open(&b->cframes, &ctx->run, sizeof(struct rx_cframe), 0));
    CN_TRY(pc_array_open(&b->names, &ctx->run, sizeof(struct rx_name), 0));
    CN_TRY(pc_array_open(&b->name_bytes, &ctx->run, 1, 0));
    CN_TRY(pc_array_open(&b->comp, &ctx->run, sizeof(struct rx_cc), 0));
    CN_TRY(pc_array_open(&b->cls_comp, &ctx->run, sizeof(struct rx_clsc), 0));
    return CN_OK;
}

static void build_close(struct rx_build *b)
{
    pc_array_close(&b->nodes);
    pc_array_close(&b->frames);
    pc_array_close(&b->cframes);
    pc_array_close(&b->names);
    pc_array_close(&b->name_bytes);
    pc_array_close(&b->comp);
    pc_array_close(&b->cls_comp);
}

cn_status exec_regex_compile(struct exec_ctx *ctx, uint8_t dialect, const struct fn_text *pattern,
                             const struct fn_text *flags, struct exec_regex *rx)
{
    return exec_regex_compile_in(ctx, dialect, pattern, flags, rx, false);
}

cn_status exec_regex_compile_in(struct exec_ctx *ctx, uint8_t dialect, const struct fn_text *pattern,
                                const struct fn_text *flags, struct exec_regex *rx, bool quiet)
{
    struct rx_build b;
    memset(&b, 0, sizeof b);
    b.quiet = quiet;
    b.ctx = ctx;
    b.rx = rx;
    b.dialect = dialect;
    rx->ctx = ctx;
    rx->dialect = dialect;
    rx_mem_open(&rx->mem, &ctx->run);
    rx_vec_open(&rx->code, &rx->mem, sizeof(struct rx_insn), 256);
    rx_vec_open(&rx->cls, &rx->mem, sizeof(struct rx_cls_op), 256);
    rx_vec_open(&rx->ranges, &rx->mem, sizeof(struct rx_range), 256);
    cn_status status = build_open(&b, ctx);
    if (status == CN_OK) fn_cps_open(&b.cps, pattern, 0);
    if (status == CN_OK && dialect == EXEC_REGEX_XPATH) status = xpath_flags(&b, flags);
    if (status == CN_OK) status = parse_all(&b);
    if (status == CN_OK) {
        rx->backtrack = b.backref || b.look;
        rx->n_groups = b.n_groups + 1;
        status = compile(&b);
    }
    if (status == CN_OK) status = mark_memo(&b);
    if (status == CN_OK) rx->mark = rx->mem.used;
    build_close(&b);
    return status;
}
