#include "exec_internal.h"
#include "exec_regex.h"

/* Gremlin steps lowered to registry calls; an openCypher row with the same meaning carries the Gremlin bit instead. */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>


enum : uint32_t {
    GR = 1u << 4,
    T_NUM = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT,
    T_INT = 1u << FMT_TAG_INTEGER,
    T_FLOAT = 1u << FMT_TAG_FLOAT,
    T_STR = 1u << FMT_TAG_STRING,
    T_LIST = 1u << FMT_TAG_LIST,
    T_MAP = 1u << FMT_TAG_MAP | 1u << FMT_TAG_VALUE_MAP,
    T_PROP = 1u << FMT_TAG_PROPERTY,
    T_NODE = 1u << FMT_TAG_NODE,
    T_REL = 1u << FMT_TAG_RELATIONSHIP,
    T_BOOL = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE,
    T_NULL = 1u << FMT_TAG_NULL,
    T_SET = 1u << FMT_TAG_SET,
    T_ANY = PLAN_TYPE_ANY_TAGS,
};

enum : uint8_t {
    NN = FUNC_NULL_IN_NULL_OUT,
    DET = FUNC_DETERMINISTIC | FUNC_FOLDABLE,
    RANDOM = FUNC_READS_RANDOM,
};

enum keep : uint8_t { KEEP_ANY, KEEP_PRESENT, KEEP_ABSENT };

static val_ref null_value(void)
{
    return (val_ref){.tag = FMT_TAG_NULL};
}

/* A null element gives null; null keys are skipped by name_wanted, so they do not turn the result null. */
static cn_status null_result(val_ref *out)
{
    *out = null_value();
    return CN_OK;
}

static val_ref int_value(int64_t value)
{
    return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = value};
}

static val_ref float_value(double value)
{
    return (val_ref){.tag = FMT_TAG_FLOAT, .u.f = value};
}

static val_ref bool_value(bool value)
{
    return (val_ref){.tag = value ? FMT_TAG_TRUE : FMT_TAG_FALSE};
}

static void item_release(struct exec_ctx *ctx, const val_ref *item)
{
    if (item->tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)item->u.raw);
}

static cn_status finish(struct fn_out *out, cn_status status, val_ref *result)
{
    if (status == CN_OK) return fn_out_end(out, result);
    fn_out_close(out);
    return status;
}

static cn_status list_open(struct exec_ctx *ctx, const val_ref *list, struct fn_iter *iter)
{
    cn_status status = fn_iter_open(iter, ctx, list);
    if (status == CN_OK && iter->tag != FMT_TAG_LIST && iter->tag != FMT_TAG_SET && iter->tag != FMT_TAG_OBJECT_PATH) {
        fn_iter_close(iter);
        return fn_type_error(ctx);
    }
    return status == CN_ERR_TYPE ? fn_type_error(ctx) : status;
}

/* A local step over one scalar sees a list of that one item. */
static cn_status as_list(struct exec_ctx *ctx, const val_ref *value, val_ref *list)
{
    if (fn_tag(value) == FMT_TAG_LIST || fn_tag(value) == FMT_TAG_SET || fn_tag(value) == FMT_TAG_OBJECT_PATH) {
        *list = *value;
        return CN_OK;
    }
    struct fn_out out;
    fn_out_init(&out, ctx, FMT_TAG_LIST);
    return finish(&out, fn_out_item(&out, value), list);
}

static cn_status equal_values(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, bool *same)
{
    int8_t tri = 0;
    CN_TRY(val_equal(left, right, VAL_CMP_GREMLIN, ctx->vals, &tri));
    *same = tri == 1;
    return CN_OK;
}

static cn_status list_holds(struct exec_ctx *ctx, const val_ref *list, uint64_t upto, const val_ref *item, bool *found)
{
    struct fn_iter iter = {0};
    val_ref key, other;
    *found = false;
    CN_TRY(list_open(ctx, list, &iter));
    cn_status status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && !*found && i < upto; i++) {
        status = fn_iter_next(&iter, &key, &other);
        if (status != CN_OK) break;
        status = equal_values(ctx, &other, item, found);
        item_release(ctx, &other);
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

struct text_sink {
    struct val_sink base;
    struct fn_out *out;
};

static cn_status text_sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return fn_out_add(((struct text_sink *)(void *)sink)->out, bytes, n);
}

static cn_status text_into(struct exec_ctx *ctx, struct fn_out *out, const val_ref *value)
{
    uint8_t tag = fn_tag(value);
    if (tag == FMT_TAG_STRING) {
        struct fn_text text;
        CN_TRY(fn_text_open(&text, ctx, value));
        return fn_text_copy(out, &text, 0, text.len);
    }
    if (tag == FMT_TAG_LIST || tag == FMT_TAG_MAP || tag == FMT_TAG_NODE || tag == FMT_TAG_RELATIONSHIP ||
        tag == FMT_TAG_PATH)
        return fn_type_error(ctx);
    struct text_sink sink = {{text_sink_write}, out};
    cn_status status = val_text(value, VAL_TEXT_PLAIN, &sink.base);
    return status == CN_ERR_TYPE ? fn_type_error(ctx) : status;
}

static bool word_is(const val_ref *value, const char *word)
{
    size_t len = strlen(word);
    if (value->tag != FMT_TAG_STRING || value->u.s.len != len) return false;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = value->u.s.ptr[i];
        if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + ('a' - 'A'));
        if (c != (uint8_t)word[i]) return false;
    }
    return true;
}

static cn_status label_into(struct exec_ctx *ctx, const val_ref *element, struct fn_out *out);

static cn_status as_text_into(struct exec_ctx *ctx, struct fn_out *out, const val_ref *value);

static cn_status literal_into(struct fn_out *out, const char *text)
{
    return fn_out_add(out, (const uint8_t *)text, strlen(text));
}

/* An element's Gremlin id: its user-supplied id (@id, 06-model.md) when it has one, else its own id. */
static cn_status element_id(struct exec_ctx *ctx, const val_ref *element, val_ref *out)
{
    CN_TRY(exec_value_prop(ctx, element, FMT_PROP_USERID, out));
    if (out->tag == FMT_TAG_NULL)
        *out = int_value((int64_t)exec_u64_at(element->u.raw, element->tag == FMT_TAG_RELATIONSHIP ? 4 : 1));
    return CN_OK;
}

/* TinkerGraph's ids are longs, so a canonical decimal string names the same id ("1" is 1). */
static val_ref id_value_of(const val_ref *value)
{
    if (value->tag != FMT_TAG_STRING || value->u.s.len == 0 || value->u.s.len > 20) return *value;
    const uint8_t *text = value->u.s.ptr;
    const size_t len = value->u.s.len, at = text[0] == '-';
    if (at == len || (text[at] == '0' && (len - at > 1 || at == 1))) return *value;
    uint64_t magnitude = 0;
    for (size_t i = at; i < len; i++) {
        if (text[i] < '0' || text[i] > '9' || magnitude > (UINT64_MAX - 9) / 10) return *value;
        magnitude = magnitude * 10 + (uint64_t)(text[i] - '0');
    }
    if (magnitude > (uint64_t)INT64_MAX + at) return *value;
    return int_value(at ? (int64_t)(0 - magnitude) : (int64_t)magnitude);
}

static cn_status fn_gr_id(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag != FMT_TAG_NODE && args[0].tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    return element_id(ctx, &args[0], out);
}

static cn_status id_into(struct exec_ctx *ctx, const val_ref *element, struct fn_out *out)
{
    val_ref id;
    CN_TRY(element_id(ctx, element, &id));
    return as_text_into(ctx, out, &id);
}

static cn_status end_id_into(struct exec_ctx *ctx, const val_ref *edge, uint32_t word, struct fn_out *out)
{
    const val_ref node = exec_element(FMT_TAG_NODE, (const uint64_t[]){exec_u64_at(edge->u.raw, 0),
                                                                        exec_u64_at(edge->u.raw, word)}, 2);
    return id_into(ctx, &node, out);
}

/* A vertex as v[id], an edge as e[id][out-label->in], as TinkerPop writes them. */
static cn_status element_into(struct exec_ctx *ctx, const val_ref *element, struct fn_out *out)
{
    if (element->tag == FMT_TAG_NODE) {
        CN_TRY(literal_into(out, "v["));
        CN_TRY(id_into(ctx, element, out));
        return literal_into(out, "]");
    }
    CN_TRY(literal_into(out, "e["));
    CN_TRY(id_into(ctx, element, out));
    CN_TRY(literal_into(out, "]["));
    CN_TRY(end_id_into(ctx, element, 1, out));
    CN_TRY(literal_into(out, "-"));
    CN_TRY(label_into(ctx, element, out));
    CN_TRY(literal_into(out, "->"));
    CN_TRY(end_id_into(ctx, element, 3, out));
    return literal_into(out, "]");
}

/* A list as [a, b] and a map as {k=v}, each item as its own text. */
static cn_status items_into(struct exec_ctx *ctx, const val_ref *value, struct fn_out *out)
{
    const bool map = fn_tag(value) == FMT_TAG_MAP;
    struct fn_iter iter = {0};
    val_ref key, item;
    CN_TRY(fn_iter_open(&iter, ctx, value));
    cn_status status = literal_into(out, map ? "{" : "[");
    for (bool first = true; status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK; first = false) {
        if (!first) status = literal_into(out, ", ");
        if (status == CN_OK && map) status = as_text_into(ctx, out, &key);
        if (status == CN_OK && map) status = literal_into(out, "=");
        if (status == CN_OK) status = as_text_into(ctx, out, &item);
        item_release(ctx, &key);
        item_release(ctx, &item);
    }
    fn_iter_close(&iter);
    if (status == CN_EOF) status = CN_OK;
    return status == CN_OK ? literal_into(out, map ? "}" : "]") : status;
}

static cn_status as_text_into(struct exec_ctx *ctx, struct fn_out *out, const val_ref *value)
{
    switch (fn_tag(value)) {
    case FMT_TAG_NODE:
    case FMT_TAG_RELATIONSHIP: return element_into(ctx, value, out);
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_MAP: return items_into(ctx, value, out);
    default: return text_into(ctx, out, value);
    }
}

/* The argument of a conversion that cannot read it, named in the message by its text. */
static cn_status parse_error(struct exec_ctx *ctx, const val_ref *value)
{
    struct fn_out text;
    fn_out_init(&text, ctx, FMT_TAG_STRING);
    cn_status status = as_text_into(ctx, &text, value);
    if (status != CN_OK) {
        fn_out_close(&text);
        return status;
    }
    val_ref built = null_value();
    CN_TRY(fn_out_end(&text, &built));
    if (built.tag == FMT_TAG_LOB_REF) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
    const cn_slice name = {built.u.s.ptr, built.u.s.len};
    return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, &name, 1);
}

static cn_status fn_as_string(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (fn_is_null(&args[0])) return parse_error(ctx, &args[0]);
    if (fn_tag(&args[0]) == FMT_TAG_STRING) {
        *out = args[0];
        return CN_OK;
    }
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    return finish(&result, as_text_into(ctx, &result, &args[0]), out);
}

static cn_status fn_as_bool(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    switch (args[0].tag) {
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE: *out = args[0]; return CN_OK;
    case FMT_TAG_INTEGER: *out = bool_value(args[0].u.i != 0); return CN_OK;
    case FMT_TAG_FLOAT: *out = bool_value(args[0].u.f != 0 && !isnan(args[0].u.f)); return CN_OK;
    default: break;
    }
    if (word_is(&args[0], "true") || word_is(&args[0], "false")) {
        *out = bool_value(word_is(&args[0], "true"));
        return CN_OK;
    }
    return parse_error(ctx, &args[0]);
}

/* asNumber() of a value that is not a string or a number: the Java class TinkerPop names for it. */
static cn_status as_number_type_error(struct exec_ctx *ctx, const val_ref *value)
{
    static const uint8_t list_name[] = "ArrayList", map_name[] = "LinkedHashMap";
    uint8_t tag = fn_tag(value);
    if (tag != FMT_TAG_LIST && tag != FMT_TAG_SET && tag != FMT_TAG_MAP) return fn_type_error(ctx);
    const cn_slice name = tag == FMT_TAG_MAP ? (cn_slice){map_name, sizeof map_name - 1}
                                             : (cn_slice){list_name, sizeof list_name - 1};
    return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, &name, 1);
}

/* An integer written in hexadecimal with a 0x prefix, as Java's Long.decode reads it, optionally signed. */
static bool hex_integer(cn_slice text, int64_t *out)
{
    size_t pos = text.len > 0 && (text.ptr[0] == '-' || text.ptr[0] == '+') ? 1 : 0;
    if (text.len < pos + 3 || text.ptr[pos] != '0' || (text.ptr[pos + 1] | 0x20) != 'x') return false;
    int64_t value = 0;
    for (pos += 2; pos < text.len; pos++) {
        uint8_t c = text.ptr[pos] | 0x20;
        int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (digit < 0 || value > INT64_MAX / 16) return false;
        value = value * 16 + digit;
    }
    *out = text.ptr[0] == '-' ? -value : value;
    return true;
}

static cn_status fn_as_number(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag == FMT_TAG_INTEGER || args[0].tag == FMT_TAG_FLOAT || fn_tag(&args[0]) == FMT_TAG_DECIMAL) {
        *out = args[0];
        return CN_OK;
    }
    if (fn_tag(&args[0]) == FMT_TAG_DATETIME)
        return fn_temporal_field(ctx, &args[0], (cn_slice){(const uint8_t *)"epochMillis", 11}, out);
    if (fn_tag(&args[0]) != FMT_TAG_STRING) return as_number_type_error(ctx, &args[0]);
    if (args[0].tag != FMT_TAG_STRING) return parse_error(ctx, &args[0]);
    int64_t whole = 0;
    double value = 0;
    if (fn_parse_integer(args[0].u.s, &whole) || hex_integer(args[0].u.s, &whole))
        *out = int_value(whole);
    else if (fn_parse_float(args[0].u.s, &value))
        *out = float_value(value);
    else
        return parse_error(ctx, &args[0]);
    return CN_OK;
}

static cn_status fn_concat(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = CN_OK;
    bool any = false;
    for (uint32_t i = 0; status == CN_OK && i < n; i++) {
        if (fn_is_null(&args[i])) continue;
        any = true;
        status = text_into(ctx, &result, &args[i]);
    }
    if (!any) {
        fn_out_close(&result);
        *out = null_value();
        return CN_OK;
    }
    return finish(&result, status, out);
}

static cn_status fn_conjoin(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_iter iter = {0};
    struct fn_out result;
    val_ref key, item;
    bool first = true;
    if (fn_is_null(&args[0])) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
    if (fn_is_null(&args[1])) {
        *out = null_value();
        return CN_OK;
    }
    CN_TRY(list_open(ctx, &args[0], &iter));
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        if (!fn_is_null(&item)) {
            if (!first) status = text_into(ctx, &result, &args[1]);
            if (status == CN_OK) status = text_into(ctx, &result, &item);
            first = false;
        }
        item_release(ctx, &item);
    }
    fn_iter_close(&iter);
    return finish(&result, status == CN_EOF ? CN_OK : status, out);
}

static cn_status fn_substring_g(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct fn_text text;
    uint64_t count = 0, from = 0, upto = 0;
    if (fn_tag(&args[0]) != FMT_TAG_STRING || args[1].tag != FMT_TAG_INTEGER ||
        (n == 3 && args[2].tag != FMT_TAG_INTEGER))
        return fn_type_error(ctx);
    CN_TRY(fn_text_open(&text, ctx, &args[0]));
    CN_TRY(fn_cp_count(&text, &count));
    int64_t length = (int64_t)count;
    int64_t begin = args[1].u.i, end = n == 3 ? args[2].u.i : length;
    if (begin < 0) begin = begin + length < 0 ? 0 : begin + length;
    if (end < 0) end = end + length < 0 ? 0 : end + length;
    if (begin > length) begin = length;
    if (end > length) end = length;
    if (end < begin) end = begin;
    CN_TRY(fn_cp_offset(&text, (uint64_t)begin, &from));
    CN_TRY(fn_cp_offset(&text, (uint64_t)end, &upto));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    return finish(&result, fn_text_copy(&result, &text, from, upto), out);
}

enum text_test { TEXT_CONTAINS, TEXT_STARTS, TEXT_ENDS };

static cn_status text_predicate(struct exec_ctx *ctx, const val_ref *args, enum text_test test, bool negate,
                                val_ref *out)
{
    struct fn_text hay, needle;
    bool found = false;
    *out = bool_value(false);
    if (fn_tag(&args[0]) != FMT_TAG_STRING || fn_tag(&args[1]) != FMT_TAG_STRING) return CN_OK;
    CN_TRY(fn_text_open(&hay, ctx, &args[0]));
    CN_TRY(fn_text_open(&needle, ctx, &args[1]));
    if (test == TEXT_CONTAINS) {
        uint64_t pos = 0;
        CN_TRY(fn_text_find(&hay, &needle, 0, &pos));
        found = pos != UINT64_MAX;
    } else if (needle.len <= hay.len) {
        CN_TRY(fn_text_equal_at(&hay, test == TEXT_STARTS ? 0 : hay.len - needle.len, &needle, &found));
    }
    *out = bool_value(negate ? !found : found);
    return CN_OK;
}

static cn_status fn_containing(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return text_predicate(ctx, args, TEXT_CONTAINS, false, out);
}

static cn_status fn_not_containing(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return text_predicate(ctx, args, TEXT_CONTAINS, true, out);
}

/* TextP.regex and TextP.notRegex: Java's syntax, a find anywhere in the value as Pattern.matcher(value).find() does. */
static cn_status regex_predicate(struct exec_ctx *ctx, const val_ref *args, bool negate, val_ref *out)
{
    struct fn_text subject, pattern;
    bool found = false;
    *out = bool_value(false);
    if (fn_tag(&args[0]) != FMT_TAG_STRING || fn_tag(&args[1]) != FMT_TAG_STRING) return CN_OK;
    CN_TRY(fn_text_open(&subject, ctx, &args[0]));
    CN_TRY(fn_text_open(&pattern, ctx, &args[1]));
    CN_TRY(exec_regex_test(ctx, EXEC_REGEX_JAVA, &pattern, nullptr, &subject, EXEC_REGEX_SEARCH, false, &found));
    *out = bool_value(negate ? !found : found);
    return CN_OK;
}

static cn_status fn_regex(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return regex_predicate(ctx, args, false, out);
}

static cn_status fn_not_regex(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return regex_predicate(ctx, args, true, out);
}

static cn_status fn_starting_with(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return text_predicate(ctx, args, TEXT_STARTS, false, out);
}

static cn_status fn_not_starting_with(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return text_predicate(ctx, args, TEXT_STARTS, true, out);
}

static cn_status fn_ending_with(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return text_predicate(ctx, args, TEXT_ENDS, false, out);
}

static cn_status fn_not_ending_with(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return text_predicate(ctx, args, TEXT_ENDS, true, out);
}

static cn_status pair_out(struct exec_ctx *ctx, struct fn_out *result, const val_ref *first, const val_ref *second)
{
    struct fn_out pair;
    val_ref value = null_value();
    fn_out_init(&pair, ctx, FMT_TAG_LIST);
    cn_status status = fn_out_item(&pair, first);
    if (status == CN_OK) status = fn_out_item(&pair, second);
    /* keep: the pair stays in this frame, so it takes no evaluation bytes */
    if (status == CN_OK)
        status = fn_out_keep(&pair, &value);
    else
        fn_out_close(&pair);
    if (status == CN_OK) status = fn_out_item(result, &value);
    item_release(ctx, &value);
    return status;
}

/* Parents precede children, so one backwards pass can build every subtree without a recursive call. */
struct tree_node {
    uint64_t child, sibling;
    val_ref key, map;
};

static cn_status tree_path(struct exec_ctx *ctx, struct pc_array *nodes, const val_ref *path)
{
    struct fn_iter iter;
    CN_TRY(fn_iter_open(&iter, ctx, path));
    uint64_t parent = 0;
    val_ref key, unused;
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &unused, &key)) == CN_OK) {
        struct tree_node node = {0}, entry = {0};
        status = pc_array_get(nodes, parent, &node);
        uint64_t i = node.child;
        while (status == CN_OK && i) {
            bool same = false;
            status = pc_array_get(nodes, i, &entry);
            if (status == CN_OK) status = equal_values(ctx, &entry.key, &key, &same);
            if (same) break;
            i = entry.sibling;
        }
        if (status == CN_OK && !i) {
            i = pc_array_size(nodes);
            entry = (struct tree_node){.key = key, .sibling = node.child};
            if (exec_tag_body(key.tag) == EXEC_BODY_BYTES) status = exec_lob_spill(ctx, &key, &entry.key);
            if (status == CN_OK) status = pc_array_set(nodes, i, &entry);
            if (status == CN_OK) {
                key = null_value();
                node.child = i;
                status = pc_array_set(nodes, parent, &node);
            } else if (key.tag != FMT_TAG_LOB_REF) {
                item_release(ctx, &entry.key);
            }
        }
        item_release(ctx, &key);
        parent = i;
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status fn_tree(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    const struct func_entry *entry = nullptr;
    CN_TRY(exec_func_find(ctx->funcs, 4, (cn_slice){(const uint8_t *)"group", 5}, 2, &entry));
    const struct exec_agg_vtab *group = entry->impl;
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
    struct pc_array nodes;
    cn_status status = pc_array_open(&nodes, &ctx->run, sizeof(struct tree_node), PC_HINT_GROW);
    if (status != CN_OK) {
        mem_slab_put(ctx->run.runtime, ctx->run.account, slab);
        return status;
    }
    status = pc_array_set(&nodes, 0, &(struct tree_node){0});
    struct fn_iter paths = {0};
    val_ref unused, path;
    if (status == CN_OK) status = fn_iter_open(&paths, ctx, args);
    while (status == CN_OK && (status = fn_iter_next(&paths, &unused, &path)) == CN_OK) {
        status = tree_path(ctx, &nodes, &path);
        item_release(ctx, &path);
    }
    fn_iter_close(&paths);
    if (status == CN_EOF) status = CN_OK;
    static const uint8_t empty[] = {0, 0};
    for (uint64_t i = pc_array_size(&nodes); status == CN_OK && i-- > 0;) {
        struct tree_node node;
        status = pc_array_get(&nodes, i, &node);
        if (status != CN_OK) break;
        if (!node.child) {
            node.map = (val_ref){.tag = FMT_TAG_MAP, .u.s = {empty, sizeof empty}};
        } else {
            group->init(ctx, slab.ptr);
            for (uint64_t j = node.child; status == CN_OK && j;) {
                struct tree_node child;
                status = pc_array_get(&nodes, j, &child);
                if (status != CN_OK) break;
                status = group->step(ctx, slab.ptr, (val_ref[]){child.key, child.map}, 2);
                j = child.sibling;
            }
            if (status == CN_OK) status = group->finalize(ctx, slab.ptr, &node.map);
            if (status == CN_OK && node.map.tag != FMT_TAG_LOB_REF) {
                if (i) {
                    status = exec_lob_spill(ctx, &node.map, &node.map);
                } else {
                    uint8_t *copy = nullptr;
                    status = exec_func_bytes(ctx, (uint32_t)node.map.u.s.len, &copy);
                    if (status == CN_OK) {
                        memcpy(copy, node.map.u.s.ptr, node.map.u.s.len);
                        node.map.u.s.ptr = copy;
                    }
                }
            }
            group->close(ctx, slab.ptr);
        }
        if (status == CN_OK && i) status = pc_array_set(&nodes, i, &node);
        if (status == CN_OK && !i) {
            *out = node.map;
            if (out->tag == FMT_TAG_LOB_REF && exec_expr_running(ctx))
                exec_lob_made(ctx->lobs, (const lob_loc *)(const void *)out->u.raw);
        }
        if (status != CN_OK) item_release(ctx, &node.map);
    }
    for (uint64_t i = 1; i < pc_array_size(&nodes); i++) {
        struct tree_node node;
        cn_status read = pc_array_get(&nodes, i, &node);
        if (status == CN_OK) status = read;
        if (read != CN_OK) continue;
        item_release(ctx, &node.key);
        item_release(ctx, &node.map);
    }
    pc_array_close(&nodes);
    mem_slab_put(ctx->run.runtime, ctx->run.account, slab);
    return status;
}

static cn_status fn_index(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    bool map = n == 3 && word_is(&args[2], "map");
    struct fn_iter iter = {0};
    struct fn_out result;
    val_ref key, item;
    int64_t place = 0;
    if (fn_tag(&args[0]) != FMT_TAG_LIST && fn_tag(&args[0]) != FMT_TAG_SET) {
        // A single value is a list of one item, so index() of it is one pair at 0.
        val_ref zero = int_value(0);
        fn_out_init(&result, ctx, map ? FMT_TAG_VALUE_MAP : FMT_TAG_LIST);
        if (map) {
            CN_TRY(fn_out_item(&result, &zero));
            return finish(&result, fn_out_item(&result, args), out);
        }
        return finish(&result, pair_out(ctx, &result, &args[0], &zero), out);
    }
    CN_TRY(list_open(ctx, &args[0], &iter));
    fn_out_init(&result, ctx, map ? (iter.count ? FMT_TAG_VALUE_MAP : FMT_TAG_MAP) : FMT_TAG_LIST);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        val_ref where = int_value(place++);
        if (map) {
            status = fn_out_item(&result, &where);
            if (status == CN_OK) status = fn_out_item(&result, &item);
        } else {
            status = pair_out(ctx, &result, &item, &where);
        }
        item_release(ctx, &item);
    }
    fn_iter_close(&iter);
    return finish(&result, status == CN_EOF ? CN_OK : status, out);
}

static cn_status append_all(struct exec_ctx *ctx, struct fn_out *result, const val_ref *list)
{
    struct fn_iter iter = {0};
    val_ref key, item;
    CN_TRY(list_open(ctx, list, &iter));
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        status = fn_out_item(result, &item);
        item_release(ctx, &item);
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

/* An error of one argument of a collection step, keyed "step:argument" or "step:traversal" as the error table names it. */
static cn_status arg_error(struct exec_ctx *ctx, const char *step, const char *part, cn_status code, uint32_t detail)
{
    char key[32];
    (void)snprintf(key, sizeof key, "%s:%s", step, part);
    const cn_slice outer = ctx->func;
    ctx->func = (cn_slice){(const uint8_t *)key, strlen(key)};
    cn_status status = exec_error(ctx, code, detail, nullptr, 0);
    ctx->func = outer;
    return status;
}

static bool is_collection(const val_ref *value)
{
    return fn_tag(value) == FMT_TAG_LIST || fn_tag(value) == FMT_TAG_SET || fn_tag(value) == FMT_TAG_OBJECT_PATH;
}

/* The incoming traverser and the argument of a collection step must both be lists or sets. args[2] is 1 when the
 * argument came from a nested traversal. */
static cn_status collection_args(struct exec_ctx *ctx, const val_ref *args, const char *step)
{
    if (fn_is_null(&args[0])) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
    if (!is_collection(&args[0])) return fn_type_error(ctx);
    const char *part = args[2].u.i != 0 ? "traversal" : "argument";
    if (fn_is_null(&args[1])) return arg_error(ctx, step, part, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE);
    if (!is_collection(&args[1])) return arg_error(ctx, step, part, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE);
    return CN_OK;
}

static cn_status fn_combine(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    CN_TRY(collection_args(ctx, args, "combine"));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = append_all(ctx, &result, &args[0]);
    if (status == CN_OK) status = append_all(ctx, &result, &args[1]);
    return finish(&result, status, out);
}

static cn_status keep_unique(struct exec_ctx *ctx, struct fn_out *result, const val_ref *list, const val_ref *other,
                             enum keep mode)
{
    struct fn_iter iter = {0};
    val_ref key, item;
    uint64_t at = 0;
    CN_TRY(list_open(ctx, list, &iter));
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        bool present = false, seen = false, wanted = mode == KEEP_ANY;
        if (mode != KEEP_ANY) {
            status = list_holds(ctx, other, UINT64_MAX, &item, &present);
            wanted = status == CN_OK && present == (mode == KEEP_PRESENT);
        }
        if (status == CN_OK && wanted) status = list_holds(ctx, list, at, &item, &seen);
        if (status == CN_OK && wanted && !seen) status = fn_out_item(result, &item);
        item_release(ctx, &item);
        at++;
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

/* The set operations give sets: each item once, in no order. */
static cn_status fn_difference(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    CN_TRY(collection_args(ctx, args, "difference"));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_SET);
    return finish(&result, keep_unique(ctx, &result, &args[0], &args[1], KEEP_ABSENT), out);
}

static cn_status fn_intersect(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    CN_TRY(collection_args(ctx, args, "intersect"));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_SET);
    return finish(&result, keep_unique(ctx, &result, &args[0], &args[1], KEEP_PRESENT), out);
}

static cn_status fn_disjunct(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    CN_TRY(collection_args(ctx, args, "disjunct"));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_SET);
    cn_status status = keep_unique(ctx, &result, &args[0], &args[1], KEEP_ABSENT);
    if (status == CN_OK) status = keep_unique(ctx, &result, &args[1], &args[0], KEEP_ABSENT);
    return finish(&result, status, out);
}

static cn_status merge_maps(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, bool traversal,
                            val_ref *out)
{
    if (fn_is_null(right))
        return arg_error(ctx, "merge", traversal ? "traversal" : "argument", CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE);
    if (fn_tag(right) != FMT_TAG_MAP) return arg_error(ctx, "merge", "map", CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE);
    return exec_value_map_join(ctx, left, right, out);
}

static cn_status fn_merge(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    const bool traversal = args[2].u.i != 0;
    if (fn_tag(&args[0]) == FMT_TAG_MAP) return merge_maps(ctx, &args[0], &args[1], traversal, out);
    if (is_collection(&args[0]) && fn_tag(&args[1]) == FMT_TAG_MAP)
        return arg_error(ctx, "merge", traversal ? "traversal" : "mismatch", CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE);
    CN_TRY(collection_args(ctx, args, "merge"));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_SET);
    cn_status status = keep_unique(ctx, &result, &args[0], &args[0], KEEP_ANY);
    if (status == CN_OK) status = keep_unique(ctx, &result, &args[1], &args[0], KEEP_ABSENT);
    return finish(&result, status, out);
}

static cn_status pair_with(struct exec_ctx *ctx, struct fn_out *result, const val_ref *left, const val_ref *right_list)
{
    struct fn_iter iter = {0};
    val_ref key, right;
    CN_TRY(list_open(ctx, right_list, &iter));
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &right)) == CN_OK) {
        status = pair_out(ctx, result, left, &right);
        item_release(ctx, &right);
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status fn_product(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_iter iter = {0};
    struct fn_out result;
    val_ref key, left;
    CN_TRY(collection_args(ctx, args, "product"));
    CN_TRY(list_open(ctx, &args[0], &iter));
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &left)) == CN_OK) {
        status = pair_with(ctx, &result, &left, &args[1]);
        item_release(ctx, &left);
    }
    fn_iter_close(&iter);
    return finish(&result, status == CN_EOF ? CN_OK : status, out);
}

static cn_status key_out(struct exec_ctx *ctx, struct fn_out *map, const val_ref *key)
{
    if (key->tag == FMT_TAG_STRING) return fn_out_key(map, key->u.s.ptr, key->u.s.len);
    struct fn_text text;
    uint8_t *bytes = nullptr;
    CN_TRY(fn_text_open(&text, ctx, key));
    if (text.len > UINT32_MAX) return fn_value_error(ctx);
    CN_TRY(exec_func_bytes(ctx, (uint32_t)text.len, &bytes));
    CN_TRY(fn_text_at(&text, 0, bytes, (uint32_t)text.len));
    return fn_out_key(map, bytes, text.len);
}

static cn_status entry_out(struct exec_ctx *ctx, struct fn_out *result, const val_ref *key, const val_ref *value)
{
    struct fn_out entry;
    val_ref built = null_value();
    bool string = fn_tag(key) == FMT_TAG_STRING;
    fn_out_init(&entry, ctx, string ? FMT_TAG_MAP : FMT_TAG_VALUE_MAP);
    cn_status status = string ? key_out(ctx, &entry, key) : fn_out_item(&entry, key);
    if (status == CN_OK) status = fn_out_item(&entry, value);
    if (status == CN_OK)
        status = fn_out_keep(&entry, &built);
    else
        fn_out_close(&entry);
    if (status == CN_OK) status = fn_out_item(result, &built);
    item_release(ctx, &built);
    return status;
}

static cn_status fn_unfold(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    if (tag == FMT_TAG_LIST) {
        *out = args[0];
        return CN_OK;
    }
    struct fn_out result;
    struct fn_iter iter = {0};
    val_ref key, value;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    if (tag == FMT_TAG_SET) return finish(&result, append_all(ctx, &result, &args[0]), out);
    if (tag != FMT_TAG_MAP && tag != FMT_TAG_VALUE_MAP) return finish(&result, fn_out_item(&result, &args[0]), out);
    cn_status status = fn_iter_open(&iter, ctx, &args[0]);
    if (status != CN_OK) {
        fn_out_close(&result);
        return status;
    }
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        status = entry_out(ctx, &result, &key, &value);
        item_release(ctx, &value);
        item_release(ctx, &key);
    }
    fn_iter_close(&iter);
    return finish(&result, status == CN_EOF ? CN_OK : status, out);
}

static cn_status map_side(struct exec_ctx *ctx, const val_ref *map, uint32_t n, bool keys, val_ref *out)
{
    struct fn_iter iter = {0};
    struct fn_out result;
    val_ref key, value;
    bool entries = fn_tag(map) == FMT_TAG_LIST;
    if (!entries && fn_tag(map) != FMT_TAG_MAP && fn_tag(map) != FMT_TAG_VALUE_MAP) return fn_type_error(ctx);
    if (n == 2 && (fn_tag(map + 1) == FMT_TAG_MAP || fn_tag(map + 1) == FMT_TAG_VALUE_MAP))
        return fn_entry_part(ctx, map, keys, false, out);
    CN_TRY(fn_iter_open(&iter, ctx, map));
    fn_out_init(&result, ctx, keys ? FMT_TAG_SET : FMT_TAG_LIST);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        if (entries) {
            val_ref part = null_value();
            status = fn_entry_part(ctx, &value, keys, false, &part);
            if (status == CN_OK) status = fn_out_item(&result, &part);
            item_release(ctx, &part);
        } else {
            status = fn_out_item(&result, keys ? &key : &value);
        }
        item_release(ctx, &value);
        item_release(ctx, &key);
    }
    fn_iter_close(&iter);
    return finish(&result, status == CN_EOF ? CN_OK : status, out);
}

static cn_status fn_select_keys(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return map_side(ctx, args, n, true, out);
}

static cn_status fn_select_values(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return map_side(ctx, args, n, false, out);
}

/* select(key) on a map keeps the traverser when the key is there, even with a null value. */
static cn_status fn_select_has(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    bool found = false;
    if (fn_tag(&args[0]) == FMT_TAG_MAP || fn_tag(&args[0]) == FMT_TAG_VALUE_MAP) {
        struct fn_iter iter = {0};
        val_ref key, value;
        CN_TRY(fn_iter_open(&iter, ctx, &args[0]));
        cn_status status = CN_OK;
        while (!found && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
            status = equal_values(ctx, &key, &args[1], &found);
            item_release(ctx, &value);
            item_release(ctx, &key);
            if (status != CN_OK) break;
        }
        fn_iter_close(&iter);
        if (status != CN_OK && status != CN_EOF) return status;
    }
    *out = bool_value(found);
    return CN_OK;
}

static cn_status rel_vertex(struct exec_ctx *ctx, const val_ref *edge, uint32_t which, val_ref *out)
{
    if (edge->tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    const uint64_t ids[2] = {exec_u64_at(edge->u.raw, 0), exec_u64_at(edge->u.raw, which)};
    *out = exec_element(FMT_TAG_NODE, ids, 2);
    return CN_OK;
}

static cn_status fn_out_v(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return rel_vertex(ctx, &args[0], 1, out);
}

static cn_status fn_in_v(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return rel_vertex(ctx, &args[0], 3, out);
}

static cn_status fn_both_v(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref ends[2];
    CN_TRY(rel_vertex(ctx, &args[0], 1, &ends[0]));
    CN_TRY(rel_vertex(ctx, &args[0], 3, &ends[1]));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = fn_out_item(&result, &ends[0]);
    if (status == CN_OK) status = fn_out_item(&result, &ends[1]);
    return finish(&result, status, out);
}

/* The path ends with the edge; the node before it is where the walk came from. */
static cn_status fn_other_v(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_iter iter = {0};
    val_ref key, item, previous = null_value(), current = null_value();
    if (args[0].tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    CN_TRY(list_open(ctx, &args[1], &iter));
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        previous = current;
        current = item;
    }
    fn_iter_close(&iter);
    if (status != CN_EOF) return status;
    if (previous.tag != FMT_TAG_NODE) return fn_value_error(ctx);
    uint32_t which = exec_u64_at(previous.u.raw, 1) == exec_u64_at(args[0].u.raw, 1) ? 3 : 1;
    return rel_vertex(ctx, &args[0], which, out);
}

/* withStrategies(SeedStrategy(seed: s)): each seeded step draws from its own java.util.Random set to s, as TinkerPop's
 * Seedable steps do, so the draws match TinkerGraph's. The lowering numbers the steps; a worker keeps the streams of
 * the statement it runs. */
enum : uint32_t { SEEDED_STREAMS = 64 };
static _Thread_local struct {
    const struct exec_ctx *ctx; /* the statement: its context, seed and count of closed ones */
    uint64_t seed;
    uint64_t closed;
    uint64_t started;
    uint64_t state[SEEDED_STREAMS];
} seeded;

/* The stream of a seeded step's (seed, number) arguments. */
static cn_status seeded_stream(struct exec_ctx *ctx, const val_ref *seed, const val_ref *number, uint64_t **out)
{
    if (seed->tag != FMT_TAG_INTEGER || number->tag != FMT_TAG_INTEGER) return fn_type_error(ctx);
    if (number->u.i < 0 || number->u.i >= SEEDED_STREAMS) return fn_value_error(ctx);
    if (seeded.ctx != ctx || seeded.seed != ctx->seed || seeded.closed != ctx->closed) {
        seeded.ctx = ctx;
        seeded.seed = ctx->seed;
        seeded.closed = ctx->closed;
        seeded.started = 0;
    }
    uint64_t bit = 1ull << number->u.i;
    if ((seeded.started & bit) == 0) {
        seeded.started |= bit;
        seeded.state[number->u.i] = ((uint64_t)seed->u.i ^ 0x5DEECE66Dull) & 0xFFFFFFFFFFFFull; // Random.setSeed
    }
    *out = &seeded.state[number->u.i];
    return CN_OK;
}

static uint32_t java_next(uint64_t *state, uint32_t bits)
{
    *state = (*state * 0x5DEECE66Dull + 0xB) & 0xFFFFFFFFFFFFull;
    return (uint32_t)(*state >> (48 - bits));
}

static double java_double(uint64_t *state)
{
    uint64_t high = java_next(state, 26);
    return (double)((high << 27) + java_next(state, 27)) * 0x1p-53;
}

cn_status fn_seeded_double(struct exec_ctx *ctx, const val_ref *seed, const val_ref *number, double *out)
{
    uint64_t *stream = nullptr;
    CN_TRY(seeded_stream(ctx, seed, number, &stream));
    *out = java_double(stream);
    return CN_OK;
}

/* Random.nextInt(bound), bound > 0: a power of two takes the high bits, any other rejects the last partial range. */
static uint32_t java_int(uint64_t *state, uint32_t bound)
{
    uint32_t r = java_next(state, 31);
    if ((bound & (bound - 1)) == 0) return (uint32_t)(((uint64_t)bound * r) >> 31);
    for (uint32_t u = r; (int64_t)u - (r = u % bound) + (bound - 1) > INT32_MAX;) u = java_next(state, 31);
    return r;
}

/* coin(value, chance[, seed, number]) */
static cn_status fn_coin(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    double chance = 0;
    if (!fn_number(&args[1], &chance)) return fn_type_error(ctx);
    if (!(chance >= 0 && chance <= 1)) return fn_value_error(ctx);
    if (n > 2) {
        uint64_t *stream = nullptr;
        CN_TRY(seeded_stream(ctx, &args[2], &args[3], &stream));
        *out = bool_value(chance >= java_double(stream));
        return CN_OK;
    }
    double draw = (double)(fn_rand_u64(ctx) >> 11) * 0x1p-53;
    *out = bool_value(draw < chance);
    return CN_OK;
}

static cn_status path_repeats(struct exec_ctx *ctx, const val_ref *path, bool *repeats)
{
    struct fn_iter iter = {0};
    val_ref key, item;
    uint64_t at = 0;
    *repeats = false;
    CN_TRY(list_open(ctx, path, &iter));
    cn_status status = CN_OK;
    while (!*repeats && status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        status = list_holds(ctx, path, at++, &item, repeats);
        item_release(ctx, &item);
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status fn_path_labels(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct fn_iter path = {0};
    CN_TRY(list_open(ctx, args, &path));
    uint64_t count = path.count;
    fn_iter_close(&path);
    struct fn_out labels;
    fn_out_init(&labels, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    for (uint64_t at = 1; at <= count && status == CN_OK; at++) {
        struct fn_out set;
        fn_out_init(&set, ctx, FMT_TAG_SET);
        for (uint32_t i = n - 1; i > 1 && status == CN_OK; i -= 2)
            if (args[i - 1].tag == FMT_TAG_INTEGER && (uint64_t)args[i - 1].u.i == at)
                status = fn_out_item(&set, &args[i]);
        val_ref item = null_value();
        if (status == CN_OK) status = fn_out_keep(&set, &item);
        else fn_out_close(&set);
        if (status == CN_OK) status = fn_out_item(&labels, &item);
        item_release(ctx, &item);
    }
    return finish(&labels, status, out);
}

static cn_status fn_simple_path(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    bool repeats = false;
    CN_TRY(path_repeats(ctx, &args[0], &repeats));
    *out = bool_value(!repeats);
    return CN_OK;
}

static cn_status fn_cyclic_path(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    bool repeats = false;
    CN_TRY(path_repeats(ctx, &args[0], &repeats));
    *out = bool_value(repeats);
    return CN_OK;
}

enum arith { ARITH_SUM, ARITH_MINUS, ARITH_MULT, ARITH_DIV, ARITH_MIN, ARITH_MAX };

/* BigDecimal arithmetic, a quotient to Java's DECIMAL128 precision of 34 digits. */
static cn_status dec_arith(struct exec_ctx *ctx, enum arith op, const val_ref *left, const val_ref *right,
                           val_ref *out)
{
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    cn_status status = op == ARITH_SUM     ? val_dec_add(left, right, &enc.base)
                       : op == ARITH_MINUS ? val_dec_sub(left, right, &enc.base)
                       : op == ARITH_MULT  ? val_dec_mul(left, right, &enc.base)
                                           : val_dec_div(left, right, 34, VAL_ROUND_HALF_EVEN, &enc.base);
    CN_TRY(fn_dec_status(ctx, status));
    uint8_t *bytes = nullptr;
    CN_TRY(exec_func_bytes(ctx, enc.len, &bytes));
    memcpy(bytes, enc.bytes, enc.len);
    base_cursor cur = {bytes, bytes + enc.len};
    return val_decode(&cur, out) ? CN_OK : CN_ERR_INTERNAL;
}

static cn_status arith(struct exec_ctx *ctx, enum arith op, const val_ref *sack, const val_ref *value, val_ref *out)
{
    bool exact = (sack->tag == FMT_TAG_DECIMAL || sack->tag == FMT_TAG_INTEGER) &&
                 (value->tag == FMT_TAG_DECIMAL || value->tag == FMT_TAG_INTEGER);
    if (exact && (sack->tag == FMT_TAG_DECIMAL || value->tag == FMT_TAG_DECIMAL) && op <= ARITH_DIV)
        return dec_arith(ctx, op, sack, value, out);
    if (sack->tag == FMT_TAG_INTEGER && value->tag == FMT_TAG_INTEGER) {
        int64_t a = sack->u.i, b = value->u.i, r = 0;
        bool overflow = false;
        switch (op) {
        case ARITH_SUM: overflow = ckd_add(&r, a, b); break;
        case ARITH_MINUS: overflow = ckd_sub(&r, a, b); break;
        case ARITH_MULT: overflow = ckd_mul(&r, a, b); break;
        case ARITH_DIV:
            overflow = b == 0 || (a == INT64_MIN && b == -1);
            if (!overflow) r = a / b;
            break;
        case ARITH_MIN: r = a < b ? a : b; break;
        case ARITH_MAX: r = a > b ? a : b; break;
        }
        if (overflow) return fn_value_error(ctx);
        *out = int_value(r);
        return CN_OK;
    }
    double a = 0, b = 0;
    if (!fn_number(sack, &a) || !fn_number(value, &b)) return fn_type_error(ctx);
    switch (op) {
    case ARITH_SUM: *out = float_value(a + b); break;
    case ARITH_MINUS: *out = float_value(a - b); break;
    case ARITH_MULT: *out = float_value(a * b); break;
    case ARITH_DIV: *out = float_value(a / b); break;
    case ARITH_MIN: *out = float_value(a < b ? a : b); break;
    case ARITH_MAX: *out = float_value(a > b ? a : b); break;
    }
    return CN_OK;
}

static cn_status fn_operator(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    const val_ref *sack = &args[1], *value = &args[2];
    if (word_is(&args[0], "assign")) {
        *out = *value;
        return CN_OK;
    }
    if (fn_is_null(value)) {
        *out = null_value();
        return CN_OK;
    }
    if (fn_is_null(sack)) {
        *out = *value;
        return CN_OK;
    }
    if (word_is(&args[0], "and") || word_is(&args[0], "or")) {
        if (fn_tag(sack) != FMT_TAG_TRUE && fn_tag(sack) != FMT_TAG_FALSE) return fn_type_error(ctx);
        if (fn_tag(value) != FMT_TAG_TRUE && fn_tag(value) != FMT_TAG_FALSE) return fn_type_error(ctx);
        bool a = sack->tag == FMT_TAG_TRUE, b = value->tag == FMT_TAG_TRUE;
        *out = bool_value(word_is(&args[0], "and") ? a && b : a || b);
        return CN_OK;
    }
    if (word_is(&args[0], "sum")) return arith(ctx, ARITH_SUM, sack, value, out);
    if (word_is(&args[0], "minus")) return arith(ctx, ARITH_MINUS, sack, value, out);
    if (word_is(&args[0], "mult")) return arith(ctx, ARITH_MULT, sack, value, out);
    if (word_is(&args[0], "div")) return arith(ctx, ARITH_DIV, sack, value, out);
    if (word_is(&args[0], "min")) return arith(ctx, ARITH_MIN, sack, value, out);
    if (word_is(&args[0], "max")) return arith(ctx, ARITH_MAX, sack, value, out);
    return fn_value_error(ctx);
}

/* addAll for cap:reduce: the initial items, then the collected ones; a set initial value keeps each item once. */
static cn_status add_all_reduce(struct exec_ctx *ctx, const val_ref *init, const val_ref *values, val_ref *out)
{
    struct fn_out all;
    fn_out_init(&all, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    if (is_collection(init)) status = append_all(ctx, &all, init);
    else if (!fn_is_null(init)) status = fn_out_item(&all, init);
    if (status == CN_OK) status = append_all(ctx, &all, values);
    if (fn_tag(init) != FMT_TAG_SET) return finish(&all, status, out);
    val_ref joined = null_value();
    CN_TRY(finish(&all, status, &joined));
    struct fn_out set;
    fn_out_init(&set, ctx, FMT_TAG_SET);
    status = keep_unique(ctx, &set, &joined, &joined, KEEP_ANY);
    item_release(ctx, &joined);
    return finish(&set, status, out);
}

/* cap() of withSideEffect(key, init, operator): init folded with each collected value by the operator. With no
 * operator ("collect"), a collection init takes the values, and any other init is the value until a step adds one. */
static cn_status fn_cap_reduce(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, val_ref *out)
{
    const val_ref *init = &args[1], *values = &args[2];
    struct fn_iter iter = {0};
    if (word_is(&args[0], "collect")) {
        if (is_collection(init) && is_collection(values)) return add_all_reduce(ctx, init, values, out);
        bool none = false;
        if (is_collection(values)) {
            CN_TRY(list_open(ctx, values, &iter));
            none = iter.count == 0;
            fn_iter_close(&iter);
        }
        *out = none ? *init : *values;
        return CN_OK;
    }
    if (!is_collection(values)) return fn_type_error(ctx);
    if (word_is(&args[0], "addall")) return add_all_reduce(ctx, init, values, out);
    if (argc > 3 && word_is(&args[0], "assign")) {
        // A global aggregate() assigns its whole collection; the other operators fold its items one by one.
        *out = *values;
        return CN_OK;
    }
    val_ref key, item, acc = *init;
    bool own = false;
    CN_TRY(list_open(ctx, values, &iter));
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        const val_ref step_args[3] = {args[0], acc, item};
        val_ref next = null_value();
        status = fn_operator(ctx, step_args, 3, &next);
        // The operator builds no long value, so a long one is the item itself, now held as the result.
        bool took = status == CN_OK && next.tag == FMT_TAG_LOB_REF;
        if (!took) item_release(ctx, &item);
        if (status != CN_OK) break;
        if (own) item_release(ctx, &acc);
        acc = next;
        own = took;
    }
    fn_iter_close(&iter);
    if (status != CN_EOF) {
        if (own) item_release(ctx, &acc);
        return status;
    }
    *out = acc;
    return CN_OK;
}

/* math(expression, variables): TinkerPop's math step with exp4j's grammar, evaluated by shunting-yard over two stacks.
 * The stacks are chains of slabs, so the nesting is bounded by memory only. The variables are the map the lowering
 * passes: _ holds the current value, every other name a label's value. A name followed by ( is a builtin function; a
 * name the map holds is its value; a constant is its value; otherwise a one-argument builtin applies to the operand
 * after it. */

enum : uint32_t { MATH_HEAD = 16, MATH_SIG = 17, MATH_EXP_CAP = 1000000000 };

enum : uint8_t {
    MOP_ADD,
    MOP_SUB,
    MOP_MUL,
    MOP_DIV,
    MOP_MOD,
    MOP_POW,
    MOP_NEG,
    MOP_FUNC,
    MOP_CALL,
    MOP_GROUP,
};

struct math_src {
    struct exec_ctx *ctx;
    const struct fn_text *text;
    const val_ref *vars;
    struct fn_cps cps;
    uint32_t cp;                /* the lookahead code point, 0 at the end */
    uint32_t cp_len;            /* its bytes, 0 at the end */
    uint64_t at;                /* its byte offset in the expression */
    uint64_t word_at, word_len; /* the name math_word read */
};

struct math_op {
    uint8_t kind;
    uint8_t args; /* the arguments a call has seen so far */
    uint16_t fn;  /* the index in math_builtins of a function */
    uint64_t at;  /* the byte offset of its token */
};

/* A stack of fixed-size items in slabs; each slab starts with its link to the slab below. */
struct math_stack {
    struct exec_ctx *ctx;
    mem_slab page;
    uint64_t count;
    uint32_t used, per_page, size;
};

static void math_stack_open(struct math_stack *s, struct exec_ctx *ctx, uint32_t size)
{
    *s = (struct math_stack){.ctx = ctx, .per_page = (MEM_SLAB_BYTES - MATH_HEAD) / size, .size = size};
}

static uint8_t *math_slot(const struct math_stack *s, void *page, uint32_t i)
{
    return (uint8_t *)page + MATH_HEAD + (uint64_t)i * s->size;
}

static cn_status math_push(struct math_stack *s, const void *item)
{
    if (s->page.ptr == nullptr || s->used == s->per_page) {
        mem_slab next = {nullptr};
        CN_TRY(mem_slab_get(s->ctx->run.runtime, s->ctx->run.account, &next));
        *(mem_slab *)next.ptr = s->page;
        s->page = next;
        s->used = 0;
    }
    memcpy(math_slot(s, s->page.ptr, s->used), item, s->size);
    s->used++;
    s->count++;
    return CN_OK;
}

/* The top item, valid until the next pop; the caller checks count first. */
static void *math_peek(const struct math_stack *s)
{
    if (s->count == 0) return nullptr;
    if (s->used > 0) return math_slot(s, s->page.ptr, s->used - 1);
    mem_slab below = *(mem_slab *)s->page.ptr;
    return math_slot(s, below.ptr, s->per_page - 1);
}

static void math_pop(struct math_stack *s, void *item)
{
    if (s->used == 0) {
        mem_slab below = *(mem_slab *)s->page.ptr;
        mem_slab_put(s->ctx->run.runtime, s->ctx->run.account, s->page);
        s->page = below;
        s->used = s->per_page;
    }
    s->used--;
    s->count--;
    memcpy(item, math_slot(s, s->page.ptr, s->used), s->size);
}

static void math_stack_close(struct math_stack *s)
{
    while (s->page.ptr != nullptr) {
        mem_slab below = *(mem_slab *)s->page.ptr;
        mem_slab_put(s->ctx->run.runtime, s->ctx->run.account, s->page);
        s->page = below;
    }
    s->used = 0;
    s->count = 0;
}

static cn_status math_fail(struct math_src *src, const char *what, uint64_t at)
{
    char message[160];
    (void)snprintf(message, sizeof message, "math: %s at offset %llu", what, (unsigned long long)at);
    return base_error_set(src->ctx->run.error, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, message);
}

static cn_status math_fail_name(struct math_src *src, const char *what, uint64_t begin, uint64_t len)
{
    char name[64], message[160];
    uint32_t n = len < sizeof name ? (uint32_t)len : (uint32_t)sizeof name - 1;
    CN_TRY(fn_text_at(src->text, begin, (uint8_t *)name, n));
    name[n] = 0;
    (void)snprintf(message, sizeof message, "math: %s '%s' at offset %llu", what, name, (unsigned long long)begin);
    return base_error_set(src->ctx->run.error, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, message);
}

static cn_status math_next(struct math_src *src)
{
    src->at = src->cps.pos;
    cn_status status = fn_cps_next(&src->cps, &src->cp, &src->cp_len);
    if (status == CN_EOF) {
        src->cp = 0;
        src->cp_len = 0;
        return CN_OK;
    }
    return status;
}

static bool math_is_space(uint32_t cp)
{
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r';
}

static bool math_is_digit(uint32_t cp)
{
    return cp >= '0' && cp <= '9';
}

/* Letters, _, and the Greek pi and phi. */
static bool math_is_name(uint32_t cp)
{
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp == '_' || cp == 0x3c0 || cp == 0x3c6;
}

static cn_status math_skip(struct math_src *src)
{
    while (src->cp_len > 0 && math_is_space(src->cp)) CN_TRY(math_next(src));
    return CN_OK;
}

/* Moves past the lookahead token and the spaces after it. */
static cn_status math_take(struct math_src *src)
{
    CN_TRY(math_next(src));
    return math_skip(src);
}

/* A number literal of any length: the first 17 significant digits form the mantissa, the other integer digits and
 * the exponent move the power of ten, and fraction digits past the 17th are dropped. */
static cn_status math_number(struct math_src *src, double *out)
{
    uint64_t mant = 0, extra = 0, kept = 0, exponent = 0;
    uint32_t sig = 0;
    bool leading = math_is_digit(src->cp), negative = false;
    while (math_is_digit(src->cp)) {
        uint32_t d = src->cp - '0';
        if (mant != 0 || d != 0) {
            if (sig < MATH_SIG) {
                mant = mant * 10 + d;
                sig++;
            } else {
                extra++;
            }
        }
        CN_TRY(math_next(src));
    }
    if (src->cp == '.') {
        CN_TRY(math_next(src));
        if (!leading && !math_is_digit(src->cp)) return math_fail(src, "syntax error", src->at);
        while (math_is_digit(src->cp)) {
            uint32_t d = src->cp - '0';
            if (mant != 0 || d != 0) {
                if (sig < MATH_SIG) {
                    mant = mant * 10 + d;
                    sig++;
                    kept++;
                }
            } else {
                kept++;
            }
            CN_TRY(math_next(src));
        }
    }
    if (src->cp == 'e' || src->cp == 'E') {
        CN_TRY(math_next(src));
        if (src->cp == '+' || src->cp == '-') {
            negative = src->cp == '-';
            CN_TRY(math_next(src));
        }
        if (!math_is_digit(src->cp)) return math_fail(src, "syntax error", src->at);
        while (math_is_digit(src->cp)) {
            if (exponent < MATH_EXP_CAP) exponent = exponent * 10 + (src->cp - '0');
            CN_TRY(math_next(src));
        }
    }
    CN_TRY(math_skip(src));
    if (mant == 0) {
        *out = 0;
        return CN_OK;
    }
    int64_t power = (int64_t)extra - (int64_t)kept + (negative ? -(int64_t)exponent : (int64_t)exponent);
    double value = (double)mant;
    *out = power >= 0 ? value * pow(10.0, (double)power) : value / pow(10.0, (double)-power);
    return CN_OK;
}

/* The name at the lookahead: its offset and length, then the spaces after it. */
static cn_status math_word(struct math_src *src)
{
    src->word_at = src->at;
    while (math_is_name(src->cp) || math_is_digit(src->cp)) CN_TRY(math_next(src));
    src->word_len = src->at - src->word_at;
    return math_skip(src);
}

/* The name math_word read, copied when it fits cap bytes; fits says whether it did. */
static cn_status math_copy_word(const struct math_src *src, char *name, uint64_t cap, bool *fits)
{
    *fits = src->word_len < cap;
    if (!*fits) return CN_OK;
    CN_TRY(fn_text_at(src->text, src->word_at, (uint8_t *)name, (uint32_t)src->word_len));
    name[src->word_len] = 0;
    return CN_OK;
}

static double math_signum(double x)
{
    return x > 0 ? 1.0 : x < 0 ? -1.0 : x;
}

static double math_to_radian(double x)
{
    return x * 0.017453292519943295;
}

static double math_to_degree(double x)
{
    return x * 57.29577951308232;
}

static const struct math_builtin {
    const char *name;
    uint8_t arity;
    double (*one)(double);
    double (*two)(double, double);
} math_builtins[] = {
    {"abs", 1, fabs, nullptr},
    {"acos", 1, acos, nullptr},
    {"asin", 1, asin, nullptr},
    {"atan", 1, atan, nullptr},
    {"cbrt", 1, cbrt, nullptr},
    {"ceil", 1, ceil, nullptr},
    {"cos", 1, cos, nullptr},
    {"cosh", 1, cosh, nullptr},
    {"exp", 1, exp, nullptr},
    {"expm1", 1, expm1, nullptr},
    {"floor", 1, floor, nullptr},
    {"log", 1, log, nullptr},
    {"log10", 1, log10, nullptr},
    {"log1p", 1, log1p, nullptr},
    {"log2", 1, log2, nullptr},
    {"pow", 2, nullptr, pow},
    {"sin", 1, sin, nullptr},
    {"sinh", 1, sinh, nullptr},
    {"sqrt", 1, sqrt, nullptr},
    {"tan", 1, tan, nullptr},
    {"tanh", 1, tanh, nullptr},
    {"signum", 1, math_signum, nullptr},
    {"toradian", 1, math_to_radian, nullptr},
    {"todegree", 1, math_to_degree, nullptr},
};

/* The index of the builtin the name names, or -1. */
static cn_status math_builtin_index(const struct math_src *src, int64_t *index)
{
    char name[16];
    bool fits = false;
    *index = -1;
    CN_TRY(math_copy_word(src, name, sizeof name, &fits));
    if (!fits) return CN_OK;
    for (size_t i = 0; i < sizeof math_builtins / sizeof math_builtins[0]; i++)
        if (strcmp(name, math_builtins[i].name) == 0) {
            *index = (int64_t)i;
            return CN_OK;
        }
    return CN_OK;
}

static const struct {
    const char *name;
    double value;
} math_constants[] = {
    {"pi", 3.141592653589793},  {"\xcf\x80", 3.141592653589793}, {"e", 2.718281828459045},
    {"phi", 1.618033988749895}, {"\xcf\x86", 1.618033988749895},
};

/* The value of the constant the name names, when it is one. */
static cn_status math_constant(const struct math_src *src, double *out, bool *found)
{
    char name[16];
    bool fits = false;
    *found = false;
    CN_TRY(math_copy_word(src, name, sizeof name, &fits));
    if (!fits) return CN_OK;
    for (size_t i = 0; i < sizeof math_constants / sizeof math_constants[0]; i++)
        if (strcmp(name, math_constants[i].name) == 0) {
            *out = math_constants[i].value;
            *found = true;
            return CN_OK;
        }
    return CN_OK;
}

/* The value of the variable the name names, when the map holds it. */
static cn_status math_variable(struct math_src *src, double *out, bool *found)
{
    struct fn_iter iter = {0};
    val_ref key, value;
    bool numeric = false;
    *found = false;
    CN_TRY(fn_iter_open(&iter, src->ctx, src->vars));
    cn_status status = CN_OK;
    while (!*found && status == CN_OK && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        struct fn_text name;
        bool same = false;
        status = fn_text_open(&name, src->ctx, &key);
        if (status == CN_OK && name.len == src->word_len)
            status = fn_text_equal_at(src->text, src->word_at, &name, &same);
        if (status == CN_OK && same) {
            *found = true;
            numeric = fn_number_of(&value, out);
        }
        item_release(src->ctx, &value);
        item_release(src->ctx, &key);
    }
    fn_iter_close(&iter);
    if (status != CN_OK && status != CN_EOF) return status;
    if (*found && !numeric) return math_fail_name(src, "non-numeric variable", src->word_at, src->word_len);
    return CN_OK;
}

static uint32_t math_prec(uint8_t kind)
{
    switch (kind) {
    case MOP_ADD:
    case MOP_SUB: return 500;
    case MOP_MUL:
    case MOP_DIV:
    case MOP_MOD: return 1000;
    case MOP_POW: return 10000;
    case MOP_NEG:
    case MOP_FUNC: return 5000;
    default: return 0;
    }
}

static cn_status math_apply(struct math_src *src, struct math_stack *values, const struct math_op *op)
{
    double a = 0, b = 0;
    if (op->kind == MOP_NEG) {
        math_pop(values, &a);
        a = -a;
        return math_push(values, &a);
    }
    if (op->kind == MOP_FUNC) {
        math_pop(values, &a);
        a = math_builtins[op->fn].one(a);
        return math_push(values, &a);
    }
    math_pop(values, &b);
    math_pop(values, &a);
    switch (op->kind) {
    case MOP_ADD: a = a + b; break;
    case MOP_SUB: a = a - b; break;
    case MOP_MUL: a = a * b; break;
    case MOP_DIV:
        if (b == 0) return math_fail(src, "division by zero", op->at);
        a = a / b;
        break;
    case MOP_MOD:
        if (b == 0) return math_fail(src, "division by zero", op->at);
        a = fmod(a, b);
        break;
    default: a = pow(a, b); break;
    }
    return math_push(values, &a);
}

/* The call's arguments, popped and applied; its arity must match the ones it has seen. */
static cn_status math_call_apply(struct math_src *src, struct math_stack *values, const struct math_op *op)
{
    const struct math_builtin *fn = &math_builtins[op->fn];
    double a = 0, b = 0;
    if (op->args != fn->arity) return math_fail(src, "wrong number of arguments for the function", op->at);
    if (fn->arity == 1) {
        math_pop(values, &a);
        a = fn->one(a);
    } else {
        math_pop(values, &b);
        math_pop(values, &a);
        a = fn->two(a, b);
    }
    return math_push(values, &a);
}

/* Applies the operators above the nearest open group or call; found says whether one was there. */
static cn_status math_unwind(struct math_src *src, struct math_stack *values, struct math_stack *ops, bool *found)
{
    *found = false;
    for (;;) {
        const struct math_op *top = math_peek(ops);
        if (top == nullptr) return CN_OK;
        if (top->kind == MOP_GROUP || top->kind == MOP_CALL) {
            *found = true;
            return CN_OK;
        }
        struct math_op op;
        math_pop(ops, &op);
        CN_TRY(math_apply(src, values, &op));
    }
}

/* Pushes a binary operator after applying the operators that bind at least as tightly; ^ is right-associative. */
static cn_status math_push_op(struct math_src *src, struct math_stack *values, struct math_stack *ops, uint8_t kind,
                              uint64_t at)
{
    uint32_t prec = math_prec(kind);
    for (;;) {
        const struct math_op *top = math_peek(ops);
        if (top == nullptr) break;
        uint32_t below = math_prec(top->kind);
        if (below < prec || (below == prec && kind == MOP_POW)) break;
        struct math_op op;
        math_pop(ops, &op);
        CN_TRY(math_apply(src, values, &op));
    }
    struct math_op op = {.kind = kind, .at = at};
    return math_push(ops, &op);
}

/* An operand directly after a number is multiplied with it. */
static cn_status math_implicit(struct math_src *src, struct math_stack *values, struct math_stack *ops, uint64_t at,
                               bool after_number)
{
    if (!after_number) return math_fail(src, "syntax error", at);
    return math_push_op(src, values, ops, MOP_MUL, at);
}

static cn_status math_run(struct math_src *src, struct math_stack *values, struct math_stack *ops, double *out)
{
    bool operand = true, after_number = false;
    while (src->cp_len > 0) {
        uint32_t c = src->cp;
        uint64_t at = src->at;
        if (math_is_digit(c) || c == '.') {
            if (!operand) return math_fail(src, "syntax error", at);
            double value = 0;
            CN_TRY(math_number(src, &value));
            CN_TRY(math_push(values, &value));
            operand = false;
            after_number = true;
        } else if (math_is_name(c)) {
            CN_TRY(math_word(src));
            if (!operand) CN_TRY(math_implicit(src, values, ops, src->word_at, after_number));
            operand = false;
            after_number = false;
            if (src->cp == '(') {
                int64_t index = -1;
                CN_TRY(math_builtin_index(src, &index));
                if (index < 0) return math_fail_name(src, "unknown function", src->word_at, src->word_len);
                CN_TRY(math_take(src));
                struct math_op op = {.kind = MOP_CALL, .args = 1, .fn = (uint16_t)index, .at = src->word_at};
                CN_TRY(math_push(ops, &op));
                operand = true;
                continue;
            }
            double value = 0;
            bool found = false;
            CN_TRY(math_variable(src, &value, &found));
            if (!found) CN_TRY(math_constant(src, &value, &found));
            if (found) {
                CN_TRY(math_push(values, &value));
                continue;
            }
            int64_t index = -1;
            CN_TRY(math_builtin_index(src, &index));
            if (index < 0) return math_fail_name(src, "unknown variable", src->word_at, src->word_len);
            if (math_builtins[index].arity != 1)
                return math_fail_name(src, "function needs parentheses", src->word_at, src->word_len);
            struct math_op op = {.kind = MOP_FUNC, .fn = (uint16_t)index, .at = src->word_at};
            CN_TRY(math_push(ops, &op));
            operand = true;
        } else if (c == '(') {
            if (!operand) CN_TRY(math_implicit(src, values, ops, at, after_number));
            CN_TRY(math_take(src));
            struct math_op op = {.kind = MOP_GROUP, .at = at};
            CN_TRY(math_push(ops, &op));
            operand = true;
            after_number = false;
        } else if (c == ')') {
            if (operand) return math_fail(src, "syntax error", at);
            bool found = false;
            CN_TRY(math_unwind(src, values, ops, &found));
            if (!found) return math_fail(src, "syntax error", at);
            struct math_op top;
            math_pop(ops, &top);
            if (top.kind == MOP_CALL) CN_TRY(math_call_apply(src, values, &top));
            CN_TRY(math_take(src));
            operand = false;
            after_number = false;
        } else if (c == ',') {
            if (operand) return math_fail(src, "syntax error", at);
            bool found = false;
            CN_TRY(math_unwind(src, values, ops, &found));
            struct math_op *top = found ? math_peek(ops) : nullptr;
            if (top == nullptr || top->kind != MOP_CALL) return math_fail(src, "a comma outside a function call", at);
            if (top->args < UINT8_MAX) top->args++;
            CN_TRY(math_take(src));
            operand = true;
            after_number = false;
        } else if (c == '+' || c == '-') {
            CN_TRY(math_take(src));
            if (operand) {
                if (c == '-') {
                    struct math_op op = {.kind = MOP_NEG, .at = at};
                    CN_TRY(math_push(ops, &op));
                }
                continue;
            }
            CN_TRY(math_push_op(src, values, ops, c == '+' ? MOP_ADD : MOP_SUB, at));
            operand = true;
            after_number = false;
        } else if (c == '*' || c == '/' || c == '%' || c == '^') {
            if (operand) return math_fail(src, "syntax error", at);
            uint8_t kind = c == '*' ? MOP_MUL : c == '/' ? MOP_DIV : c == '%' ? MOP_MOD : MOP_POW;
            CN_TRY(math_take(src));
            CN_TRY(math_push_op(src, values, ops, kind, at));
            operand = true;
            after_number = false;
        } else {
            return math_fail(src, "syntax error", at);
        }
    }
    if (operand) return math_fail(src, "syntax error", src->at);
    for (;;) {
        const struct math_op *top = math_peek(ops);
        if (top == nullptr) break;
        if (top->kind == MOP_GROUP || top->kind == MOP_CALL) return math_fail(src, "syntax error", top->at);
        struct math_op op;
        math_pop(ops, &op);
        CN_TRY(math_apply(src, values, &op));
    }
    if (values->count != 1) return math_fail(src, "syntax error", src->at);
    math_pop(values, out);
    return CN_OK;
}

static cn_status fn_math(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_text text;
    if (fn_tag(&args[0]) != FMT_TAG_STRING || fn_tag(&args[1]) != FMT_TAG_MAP) return fn_type_error(ctx);
    CN_TRY(fn_text_open(&text, ctx, &args[0]));
    struct math_src src = {.ctx = ctx, .text = &text, .vars = &args[1]};
    fn_cps_open(&src.cps, &text, 0);
    struct math_stack values, ops;
    math_stack_open(&values, ctx, sizeof(double));
    math_stack_open(&ops, ctx, sizeof(struct math_op));
    double value = 0;
    cn_status status = math_next(&src);
    if (status == CN_OK) status = math_skip(&src);
    if (status == CN_OK) status = math_run(&src, &values, &ops, &value);
    math_stack_close(&values);
    math_stack_close(&ops);
    if (status != CN_OK) return status;
    *out = float_value(value);
    return CN_OK;
}
struct number_sum {
    int64_t whole;
    double part;
    uint64_t count;
    bool floats;
    bool decimal; /* once a decimal came, integers and decimals add exactly into exact, a decimal encoded */
    struct fn_enc_sink exact;
};

static cn_status sum_double(struct exec_ctx *ctx, const struct number_sum *sum, double *out)
{
    if (sum->floats) {
        *out = sum->part;
        return CN_OK;
    }
    if (!sum->decimal) {
        *out = (double)sum->whole;
        return CN_OK;
    }
    val_ref exact = {.tag = FMT_TAG_NULL};
    base_cursor cur = {sum->exact.bytes, sum->exact.bytes + sum->exact.len};
    if (!val_decode(&cur, &exact)) return CN_ERR_INTERNAL;
    return fn_number_of(&exact, out) ? CN_OK : fn_type_error(ctx);
}

static cn_status add_exact(struct exec_ctx *ctx, struct number_sum *sum, const val_ref *item)
{
    val_ref total = {.tag = FMT_TAG_INTEGER, .u.i = sum->whole};
    if (sum->decimal) {
        base_cursor cur = {sum->exact.bytes, sum->exact.bytes + sum->exact.len};
        if (!val_decode(&cur, &total)) return CN_ERR_INTERNAL;
    }
    struct fn_enc_sink next = {{fn_enc_write}, 0, {0}};
    CN_TRY(fn_dec_status(ctx, val_dec_add(&total, item, &next.base)));
    sum->exact = next;
    sum->decimal = true;
    sum->whole = 0;
    return CN_OK;
}

static cn_status add_number(struct exec_ctx *ctx, struct number_sum *sum, const val_ref *item)
{
    if (fn_is_null(item)) return CN_OK;
    if (!sum->floats && (item->tag == FMT_TAG_DECIMAL || (item->tag == FMT_TAG_INTEGER && sum->decimal))) {
        CN_TRY(add_exact(ctx, sum, item));
    } else if (!sum->floats && item->tag == FMT_TAG_INTEGER) {
        if (ckd_add(&sum->whole, sum->whole, item->u.i)) return fn_value_error(ctx);
    } else {
        double value = 0;
        if (!fn_number_of(item, &value)) return fn_type_error(ctx);
        if (!sum->floats) {
            CN_TRY(sum_double(ctx, sum, &sum->part));
            sum->floats = true;
        }
        sum->part += value;
    }
    sum->count++;
    return CN_OK;
}

/* The exact total as a decimal value in a result of its own, which lives past this function. */
static cn_status exact_out(struct exec_ctx *ctx, const struct number_sum *sum, val_ref *out)
{
    uint8_t *bytes = nullptr;
    CN_TRY(exec_func_bytes(ctx, sum->exact.len, &bytes));
    memcpy(bytes, sum->exact.bytes, sum->exact.len);
    base_cursor cur = {bytes, bytes + sum->exact.len};
    return val_decode(&cur, out) ? CN_OK : CN_ERR_INTERNAL;
}

static cn_status sum_list(struct exec_ctx *ctx, const val_ref *list, struct number_sum *sum)
{
    struct fn_iter iter = {0};
    val_ref key, item;
    CN_TRY(list_open(ctx, list, &iter));
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        status = add_number(ctx, sum, &item);
        item_release(ctx, &item);
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status fn_sum_local(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref list;
    CN_TRY(as_list(ctx, &args[0], &list));
    struct number_sum sum = {0};
    CN_TRY(sum_list(ctx, &list, &sum));
    if (sum.count == 0) {
        *out = null_value();
        return CN_OK;
    }
    if (sum.floats) {
        *out = float_value(sum.part);
        return CN_OK;
    }
    if (sum.decimal) return exact_out(ctx, &sum, out);
    *out = int_value(sum.whole);
    return CN_OK;
}

static cn_status fn_mean_local(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref list;
    CN_TRY(as_list(ctx, &args[0], &list));
    struct number_sum sum = {0};
    CN_TRY(sum_list(ctx, &list, &sum));
    if (sum.count == 0) {
        *out = null_value();
        return CN_OK;
    }
    double total = 0;
    CN_TRY(sum_double(ctx, &sum, &total));
    *out = float_value(total / (double)sum.count);
    return CN_OK;
}

static cn_status fn_count_local(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (fn_tag(&args[0]) == FMT_TAG_MAP || fn_tag(&args[0]) == FMT_TAG_VALUE_MAP) {
        // A map counts its entries.
        struct fn_iter entries = {0};
        CN_TRY(fn_iter_open(&entries, ctx, &args[0]));
        *out = int_value((int64_t)entries.count);
        fn_iter_close(&entries);
        return CN_OK;
    }
    val_ref list;
    CN_TRY(as_list(ctx, &args[0], &list));
    struct fn_iter iter = {0};
    CN_TRY(list_open(ctx, &list, &iter));
    *out = int_value((int64_t)iter.count);
    fn_iter_close(&iter);
    return CN_OK;
}

static cn_status best_local(struct exec_ctx *ctx, const val_ref *list, int8_t want, val_ref *out)
{
    struct fn_iter iter = {0};
    val_ref key, item, best = null_value();
    bool have = false, floats = false;
    CN_TRY(list_open(ctx, list, &iter));
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        if (fn_is_null(&item)) {
            item_release(ctx, &item);
            continue;
        }
        floats = floats || item.tag == FMT_TAG_FLOAT;
        int8_t ord = 0;
        uint8_t rel = 0;
        if (!have) {
            ord = want;
        } else {
            status = val_compare(&item, &best, VAL_CMP_GREMLIN, ctx->vals, &ord, &rel);
        }
        if (status == CN_OK && ord == want) {
            item_release(ctx, &best);
            best = item;
            have = true;
        } else {
            item_release(ctx, &item);
        }
    }
    fn_iter_close(&iter);
    if (status != CN_EOF) {
        item_release(ctx, &best);
        return status;
    }
    // Comparing with a float widens an integer to a float, so a list with floats gives a float best.
    if (floats && best.tag == FMT_TAG_INTEGER) best = float_value((double)best.u.i);
    *out = best;
    return CN_OK;
}

static cn_status fn_min_local(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref list;
    CN_TRY(as_list(ctx, &args[0], &list));
    return best_local(ctx, &list, -1, out);
}

static cn_status fn_max_local(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref list;
    CN_TRY(as_list(ctx, &args[0], &list));
    return best_local(ctx, &list, 1, out);
}

static cn_status fn_dedup_rows(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_iter keys = {0}, rows = {0};
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    CN_TRY(list_open(ctx, args, &rows));
    cn_status status = list_open(ctx, args + 1, &keys);
    for (uint64_t i = 0; status == CN_OK && i < keys.count; i++) {
        val_ref unused, key = null_value(), row = null_value();
        bool seen = false;
        status = fn_iter_next(&keys, &unused, &key);
        if (status == CN_OK) status = fn_iter_next(&rows, &unused, &row);
        if (status == CN_OK) status = list_holds(ctx, args + 1, i, &key, &seen);
        if (status == CN_OK && !seen) status = fn_out_item(&result, &row);
        item_release(ctx, &key);
        item_release(ctx, &row);
    }
    fn_iter_close(&keys);
    fn_iter_close(&rows);
    return finish(&result, status, out);
}

static cn_status fn_dedup_local(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (!is_collection(&args[0])) {
        *out = args[0];
        return CN_OK;
    }
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_SET);
    return finish(&result, keep_unique(ctx, &result, &args[0], &args[0], KEEP_ANY), out);
}

static bool count_arg(const val_ref *value, int64_t *count)
{
    if (value->tag != FMT_TAG_INTEGER) return false;
    *count = value->u.i;
    return true;
}

/* The local steps over a map take its entries in the map's order; over a list or set, its items. */
static bool is_sequence(const val_ref *value)
{
    return is_collection(value) || fn_tag(value) == FMT_TAG_MAP;
}

static uint8_t window_tag(const val_ref *value)
{
    return fn_tag(value) == FMT_TAG_MAP ? FMT_TAG_MAP : FMT_TAG_LIST;
}

static cn_status window_open(struct exec_ctx *ctx, const val_ref *value, struct fn_iter *iter)
{
    return fn_tag(value) == FMT_TAG_MAP ? fn_iter_open(iter, ctx, value) : list_open(ctx, value, iter);
}

/* The items from index from up to upto of a list or set, or the entries of a map, which keep their keys. */
static cn_status list_window(struct exec_ctx *ctx, struct fn_out *result, const val_ref *list, uint64_t from,
                             uint64_t upto)
{
    struct fn_iter iter = {0};
    val_ref key, item;
    bool keyed = fn_tag(list) == FMT_TAG_MAP;
    CN_TRY(window_open(ctx, list, &iter));
    cn_status status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && i < upto && (status = fn_iter_next(&iter, &key, &item)) == CN_OK; i++) {
        if (i >= from && keyed) status = fn_out_key(result, key.u.s.ptr, key.u.s.len);
        if (i >= from && status == CN_OK) status = fn_out_item(result, &item);
        item_release(ctx, &key);
        item_release(ctx, &item);
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status fn_limit_local(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_out result;
    int64_t limit = 0;
    if (!count_arg(&args[1], &limit)) return fn_type_error(ctx);
    if (limit < 0) return fn_value_error(ctx);
    if (!is_sequence(&args[0])) {
        *out = args[0];
        return CN_OK;
    }
    fn_out_init(&result, ctx, window_tag(&args[0]));
    cn_status status = list_window(ctx, &result, &args[0], 0, (uint64_t)limit);
    return finish(&result, status, out);
}

static cn_status fn_skip_local(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    int64_t skip = 0;
    if (!count_arg(&args[1], &skip)) return fn_type_error(ctx);
    if (skip < 0) return fn_value_error(ctx);
    if (!is_sequence(&args[0])) {
        *out = args[0];
        return CN_OK;
    }
    struct fn_out result;
    fn_out_init(&result, ctx, window_tag(&args[0]));
    cn_status status = list_window(ctx, &result, &args[0], (uint64_t)skip, UINT64_MAX);
    return finish(&result, status, out);
}

static cn_status fn_range_local(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    int64_t low = 0, high = 0;
    if (!count_arg(&args[1], &low) || !count_arg(&args[2], &high)) return fn_type_error(ctx);
    if (low < 0 || high < 0) return fn_value_error(ctx);
    if (!is_sequence(&args[0])) {
        *out = args[0];
        return CN_OK;
    }
    struct fn_out result;
    fn_out_init(&result, ctx, window_tag(&args[0]));
    cn_status status = list_window(ctx, &result, &args[0], (uint64_t)low, (uint64_t)high);
    return finish(&result, status, out);
}

static cn_status fn_tail_local(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    int64_t last = 0;
    if (!count_arg(&args[1], &last)) return fn_type_error(ctx);
    if (last < 0) return fn_value_error(ctx);
    if (!is_sequence(&args[0])) {
        *out = args[0];
        return CN_OK;
    }
    struct fn_iter iter = {0};
    CN_TRY(window_open(ctx, &args[0], &iter));
    uint64_t length = iter.count;
    fn_iter_close(&iter);
    struct fn_out result;
    fn_out_init(&result, ctx, window_tag(&args[0]));
    uint64_t from = (uint64_t)last >= length ? 0 : length - (uint64_t)last;
    cn_status status = list_window(ctx, &result, &args[0], from, UINT64_MAX);
    return finish(&result, status, out);
}

/* The quantifiers' list: a value that is not a list gives null, which the filter drops. */
static cn_status fn_list_only(struct exec_ctx *, const val_ref *args, uint32_t, val_ref *out)
{
    *out = fn_tag(&args[0]) == FMT_TAG_LIST ? args[0] : null_value();
    return CN_OK;
}

/* Collections.shuffle swaps whole traversers, including the bulk of a run of equal traversers. Keep positions
 * in the folded rows so shuffling a long list never copies the rows into the working array. */
struct shuffle_run {
    union {
        base_cursor cur;
        struct val_items_mark mark;
    } start;
    uint64_t count;
};

static cn_status shuffle_runs(struct exec_ctx *ctx, struct fn_iter *rows, struct pc_array *runs)
{
    uint8_t bytes[FMT_INLINE_VALUE_MAX + 16];
    val_ref previous = null_value();
    struct shuffle_run run = {0};
    cn_status status = CN_OK;
    for (uint64_t i = 0; i < rows->count && status == CN_OK; i++) {
        struct shuffle_run next = {.count = 1};
        if (rows->items == nullptr) next.start.cur = rows->cur;
        else if (!val_items_mark(rows->items, &next.start.mark)) {
            status = CN_ERR_INTERNAL;
            break;
        }
        val_ref unused, row = null_value(), key = null_value();
        status = fn_iter_next(rows, &unused, &row);
        struct fn_iter cells = {0};
        if (status == CN_OK) status = list_open(ctx, &row, &cells);
        for (uint64_t j = 0; j < cells.count && status == CN_OK; j++) {
            item_release(ctx, &key);
            status = fn_iter_next(&cells, &unused, &key);
        }
        bool same = false;
        if (status == CN_OK && i) status = equal_values(ctx, &key, &previous, &same);
        item_release(ctx, &previous);
        previous = null_value();
        base_wcursor room = {bytes, bytes + sizeof bytes};
        if (status == CN_OK && !exec_value_write(&room, &key)) status = CN_ERR_INTERNAL;
        base_cursor copy = {bytes, room.p};
        if (status == CN_OK && !exec_value_read(&copy, &previous)) status = CN_ERR_INTERNAL;
        fn_iter_close(&cells);
        item_release(ctx, &row);
        if (same) run.count++;
        else {
            if (i && status == CN_OK) status = pc_array_set(runs, pc_array_size(runs), &run);
            run = next;
        }
    }
    item_release(ctx, &previous);
    if (status == CN_OK && run.count) status = pc_array_set(runs, pc_array_size(runs), &run);
    return status;
}

static cn_status fn_shuffle(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint64_t *stream = nullptr;
    CN_TRY(seeded_stream(ctx, &args[1], &args[2], &stream));
    struct pc_array runs;
    CN_TRY(pc_array_open(&runs, &ctx->run, sizeof(struct shuffle_run), PC_HINT_GROW));
    struct fn_iter rows = {0};
    cn_status status = list_open(ctx, args, &rows);
    if (status == CN_OK) status = shuffle_runs(ctx, &rows, &runs);
    uint64_t n = pc_array_size(&runs);
    for (uint64_t i = n; status == CN_OK && i > 1; i--) {
        uint64_t at = i <= INT32_MAX ? java_int(stream, (uint32_t)i) : (uint64_t)(java_double(stream) * (double)i);
        struct shuffle_run a, b;
        status = pc_array_get(&runs, i - 1, &a);
        if (status == CN_OK) status = pc_array_get(&runs, at, &b);
        if (status == CN_OK) status = pc_array_set(&runs, i - 1, &b);
        if (status == CN_OK) status = pc_array_set(&runs, at, &a);
    }
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    for (uint64_t i = 0; status == CN_OK && i < n; i++) {
        struct shuffle_run run;
        status = pc_array_get(&runs, i, &run);
        if (status != CN_OK) break;
        if (rows.items == nullptr) rows.cur = run.start.cur;
        else val_items_resume(rows.items, &run.start.mark);
        for (uint64_t j = 0; status == CN_OK && j < run.count; j++) {
            val_ref unused, item = null_value();
            status = fn_iter_next(&rows, &unused, &item);
            if (status == CN_OK) status = fn_out_item(&result, &item);
            item_release(ctx, &item);
        }
    }
    pc_array_close(&runs);
    fn_iter_close(&rows);
    return finish(&result, status, out);
}

/* SampleLocalStep's seeded draws: a list longer than need gives need items, each taken out of the rest at
 * nextInt(rest), in the order drawn. */
static cn_status sample_seeded(struct exec_ctx *ctx, const val_ref *list, uint64_t length, uint64_t need,
                               uint64_t *stream, val_ref *out)
{
    uint8_t *rest = nullptr; // the indexes not taken yet, 4 bytes each
    if (length > UINT32_MAX / 4) return fn_value_error(ctx);
    CN_TRY(exec_func_bytes(ctx, (uint32_t)length * 4, &rest));
    for (uint32_t i = 0; i < length; i++) memcpy(rest + 4 * i, &i, 4);
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    for (uint64_t left = length; status == CN_OK && left > length - need; left--) {
        uint32_t at = java_int(stream, (uint32_t)left), index = 0;
        memcpy(&index, rest + 4 * at, 4);
        memmove(rest + 4 * at, rest + 4 * (at + 1), 4 * (left - at - 1));
        status = list_window(ctx, &result, list, index, index + 1);
    }
    return finish(&result, status, out);
}

/* sample:local(value, n[, seed, number]) */
static cn_status fn_sample_local(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    int64_t wanted = 0;
    if (!count_arg(&args[1], &wanted)) return fn_type_error(ctx);
    if (wanted < 0) return fn_value_error(ctx);
    if (!is_collection(&args[0])) {
        *out = args[0];
        return CN_OK;
    }
    struct fn_iter iter = {0};
    val_ref key, item;
    CN_TRY(list_open(ctx, &args[0], &iter));
    uint64_t length = iter.count, need = (uint64_t)wanted < length ? (uint64_t)wanted : length;
    if (n > 2) {
        fn_iter_close(&iter);
        uint64_t *stream = nullptr;
        CN_TRY(seeded_stream(ctx, &args[2], &args[3], &stream));
        if (need == length) {
            *out = args[0];
            return CN_OK;
        }
        return sample_seeded(ctx, &args[0], length, need, stream, out);
    }
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && i < length && (status = fn_iter_next(&iter, &key, &item)) == CN_OK; i++) {
        uint64_t left = length - i;
        if (need > 0 && fn_rand_u64(ctx) % left < need) {
            status = fn_out_item(&result, &item);
            need--;
        }
        item_release(ctx, &item);
    }
    fn_iter_close(&iter);
    return finish(&result, status == CN_EOF ? CN_OK : status, out);
}

/* String.hashCode over the UTF-16 code units, spread as java.util.HashMap.hash does; *is_string false for others. */
static cn_status java_hash(struct exec_ctx *ctx, const val_ref *row, uint32_t *out, bool *is_string)
{
    struct fn_iter iter = {0};
    val_ref unused, key;
    CN_TRY(list_open(ctx, row, &iter));
    cn_status status = fn_iter_next(&iter, &unused, &key);
    fn_iter_close(&iter);
    *is_string = status == CN_OK && fn_tag(&key) == FMT_TAG_STRING;
    if (status != CN_OK || !*is_string) return status == CN_EOF ? CN_OK : status;
    struct fn_text text;
    struct fn_cps cps;
    uint32_t cp = 0, len = 0, h = 0;
    status = fn_text_open(&text, ctx, &key);
    if (status == CN_OK) fn_cps_open(&cps, &text, 0);
    while (status == CN_OK && (status = fn_cps_next(&cps, &cp, &len)) == CN_OK) {
        if (cp >= 0x10000) h = 31 * h + 0xD800 + ((cp - 0x10000) >> 10);
        h = 31 * h + (cp >= 0x10000 ? 0xDC00 + ((cp - 0x10000) & 0x3FF) : cp);
    }
    item_release(ctx, &key);
    *out = h ^ (h >> 16);
    return status == CN_EOF ? CN_OK : status;
}

static int bucket_cmp(const void *a, const void *b)
{
    uint64_t x = 0, y = 0;
    memcpy(&x, a, 8);
    memcpy(&y, b, 8);
    return (x > y) - (x < y);
}

/* hashmap:order(rows): rows keyed by their first item, in the order a java.util.HashMap of those string keys iterates
 * them: by bucket in the table their count grows it to, then as given. TinkerPop's group() reduces its keys in that
 * order, so a seeded step in its value traversal draws from one key to the next in it. Other keys keep their order. */
static cn_status fn_hashmap_order(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_iter iter = {0};
    val_ref unused, row;
    CN_TRY(list_open(ctx, &args[0], &iter));
    uint64_t n = iter.count, table = 16;
    while (n > table / 4 * 3) table *= 2;
    uint8_t *order = nullptr; // bucket << 32 | index, 8 bytes each
    cn_status status = n > UINT32_MAX / 8 ? fn_value_error(ctx) : exec_func_bytes(ctx, (uint32_t)n * 8, &order);
    bool strings = true;
    for (uint64_t i = 0; status == CN_OK && strings && (status = fn_iter_next(&iter, &unused, &row)) == CN_OK; i++) {
        uint32_t hash = 0;
        status = java_hash(ctx, &row, &hash, &strings);
        uint64_t entry = (hash & (table - 1)) << 32 | i;
        memcpy(order + 8 * i, &entry, 8);
        item_release(ctx, &row);
    }
    fn_iter_close(&iter);
    if (status != CN_EOF && status != CN_OK) return status;
    if (!strings) {
        *out = args[0];
        return CN_OK;
    }
    qsort(order, n, 8, bucket_cmp);
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && i < n; i++) {
        uint64_t entry = 0;
        memcpy(&entry, order + 8 * i, 8);
        status = list_window(ctx, &result, &args[0], entry & UINT32_MAX, (entry & UINT32_MAX) + 1);
    }
    return finish(&result, status, out);
}

struct label_join {
    struct exec_ctx *ctx;
    struct fn_out *text;
    uint32_t n;
};

static cn_status label_join_add(void *arg, uint64_t label)
{
    struct label_join *join = arg;
    val_ref name;
    CN_TRY(fn_element_name(join->ctx, FMT_NAME_LABEL, label, &name));
    if (join->n++ > 0) CN_TRY(fn_out_add(join->text, (const uint8_t *)"::", 2));
    struct fn_text text;
    CN_TRY(fn_text_open(&text, join->ctx, &name));
    return fn_text_copy(join->text, &text, 0, text.len);
}

static cn_status label_into(struct exec_ctx *ctx, const val_ref *element, struct fn_out *out)
{
    if (element->tag == FMT_TAG_RELATIONSHIP) {
        val_ref name;
        CN_TRY(fn_element_name(ctx, FMT_NAME_RTYPE, exec_u64_at(element->u.raw, 2), &name));
        struct fn_text text;
        CN_TRY(fn_text_open(&text, ctx, &name));
        return fn_text_copy(out, &text, 0, text.len);
    }
    struct label_join join = {ctx, out, 0};
    return fn_element_labels(ctx, element, label_join_add, &join);
}

static cn_status label_string(struct exec_ctx *ctx, const val_ref *element, val_ref *out)
{
    struct fn_out text;
    fn_out_init(&text, ctx, FMT_TAG_STRING);
    return finish(&text, label_into(ctx, element, &text), out);
}

static uint32_t owner_size(const val_ref *item)
{
    return item->u.s.ptr[0] == FMT_TAG_RELATIONSHIP ? 40 : 16;
}

static cn_status fn_key(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag != FMT_TAG_PROPERTY) return fn_type_error(ctx);
    const uint8_t *body = args[0].u.s.ptr;
    return fn_element_name(ctx, FMT_NAME_PROPERTY, exec_u64_at(body + 1 + owner_size(&args[0]), 0), out);
}

/* A vertex property is an element whose label is its key; a relationship's property is no element. */
static cn_status fn_label(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag == FMT_TAG_PROPERTY && args[0].u.s.ptr[0] == FMT_TAG_NODE) return fn_key(ctx, args, 1, out);
    if (args[0].tag != FMT_TAG_NODE && args[0].tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    return label_string(ctx, &args[0], out);
}

static cn_status fn_value(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag != FMT_TAG_PROPERTY) return fn_type_error(ctx);
    return fn_item_value(ctx, &args[0], out);
}

/* The key that orders and dedups a value: a relationship's property is its key then its value, so two equal ones are one,
 * as TinkerPop compares them; a vertex property and any other value is its own key. */
static cn_status fn_value_key(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag != FMT_TAG_PROPERTY || args[0].u.s.ptr[0] != FMT_TAG_RELATIONSHIP) {
        *out = args[0];
        return CN_OK;
    }
    val_ref key = {0}, value = {0};
    CN_TRY(fn_key(ctx, args, 1, &key));
    CN_TRY(fn_value(ctx, args, 1, &value));
    struct fn_out pair;
    fn_out_init(&pair, ctx, FMT_TAG_LIST);
    cn_status status = fn_out_item(&pair, &key);
    if (status == CN_OK) status = fn_out_item(&pair, &value);
    return finish(&pair, status, out);
}

/* A host procedure cannot yield a property, so a service that yields TinkerPop's matching property yields its element
 * instead, which element() keeps. */
static cn_status fn_element_of(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag == FMT_TAG_NODE || args[0].tag == FMT_TAG_RELATIONSHIP) {
        *out = args[0];
        return CN_OK;
    }
    if (args[0].tag != FMT_TAG_PROPERTY) return fn_type_error(ctx);
    const uint8_t *body = args[0].u.s.ptr;
    const uint32_t owner = owner_size(&args[0]);
    *out = (val_ref){.tag = body[0]};
    memcpy(out->u.raw, body + 1, owner);
    return CN_OK;
}

static cn_status text_equal(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, bool *same)
{
    struct fn_text a, b;
    CN_TRY(fn_text_open(&a, ctx, left));
    CN_TRY(fn_text_open(&b, ctx, right));
    if (a.len != b.len) {
        *same = false;
        return CN_OK;
    }
    return fn_text_equal_at(&a, 0, &b, same);
}

static cn_status name_wanted(struct exec_ctx *ctx, const val_ref *name, const val_ref *names, uint32_t count, bool *wanted)
{
    *wanted = count == 0;
    for (uint32_t i = 0; i < count; i++) {
        if (fn_is_null(&names[i])) continue;
        if (fn_tag(&names[i]) != FMT_TAG_STRING) return fn_type_error(ctx);
        bool same = false;
        CN_TRY(text_equal(ctx, name, &names[i], &same));
        *wanted = *wanted || same;
    }
    return CN_OK;
}

static cn_status element_values(struct exec_ctx *ctx, const val_ref *args, uint32_t n, uint8_t mode, val_ref *out)
{
    if (fn_is_null(&args[0])) return null_result(out);
    if (args[0].tag != FMT_TAG_NODE && args[0].tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    uint32_t count = 0;
    val_ref *pairs = nullptr;
    CN_TRY(fn_element_entries(ctx, &args[0], mode, &count, &pairs));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    for (uint32_t i = 0; status == CN_OK && i < count; i++) {
        bool wanted = false;
        status = name_wanted(ctx, &pairs[2 * i], args + 1, n - 1, &wanted);
        if (status == CN_OK && wanted) status = fn_out_item(&result, &pairs[2 * i + 1]);
    }
    return finish(&result, status, out);
}

static cn_status fn_values(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return element_values(ctx, args, n, FN_ENTRY_VALUE, out);
}

static cn_status fn_properties_of(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return element_values(ctx, args, n, FN_ENTRY_ITEM, out);
}

/* What valueMap() adds to the plain grouping: the element's tokens (1 ~id, 2 ~label) and whether a single value
 * is unfolded, as by(unfold()) does. */
struct value_opts {
    const val_ref *element;
    uint8_t tokens;
    bool unfold;
};

static cn_status token_entries(struct exec_ctx *ctx, struct fn_out *map, const struct value_opts *opts)
{
    const val_ref *element = opts->element;
    if (opts->tokens & 1) {
        val_ref id;
        CN_TRY(element_id(ctx, element, &id));
        CN_TRY(fn_out_key(map, (const uint8_t *)"~id", 3));
        CN_TRY(fn_out_item(map, &id));
    }
    if (opts->tokens & 2) {
        val_ref label;
        CN_TRY(label_string(ctx, element, &label));
        CN_TRY(fn_out_key(map, (const uint8_t *)"~label", 6));
        CN_TRY(fn_out_item(map, &label));
        item_release(ctx, &label);
    }
    return CN_OK;
}

static cn_status grouped_map(struct exec_ctx *ctx, const val_ref *pairs, uint32_t count, const val_ref *names,
                             uint32_t n_names, const struct value_opts *opts, val_ref *out)
{
    struct fn_out map;
    fn_out_init(&map, ctx, FMT_TAG_MAP);
    cn_status status = CN_OK;
    uint32_t from = 0;
    while (status == CN_OK && from < count) {
        uint32_t to = from + 1;
        bool same = true, wanted = false;
        while (status == CN_OK && to < count && same) {
            status = text_equal(ctx, &pairs[2 * from], &pairs[2 * to], &same);
            if (status == CN_OK && same) to++;
        }
        if (status == CN_OK) status = name_wanted(ctx, &pairs[2 * from], names, n_names, &wanted);
        if (status == CN_OK && wanted && opts->unfold && to - from == 1) {
            status = key_out(ctx, &map, &pairs[2 * from]);
            if (status == CN_OK) status = fn_out_item(&map, &pairs[2 * from + 1]);
        } else if (status == CN_OK && wanted) {
            struct fn_out list;
            val_ref built = null_value();
            fn_out_init(&list, ctx, FMT_TAG_LIST);
            for (uint32_t k = from; status == CN_OK && k < to; k++) status = fn_out_item(&list, &pairs[2 * k + 1]);
            if (status == CN_OK)
                status = fn_out_keep(&list, &built);
            else
                fn_out_close(&list);
            if (status == CN_OK) status = key_out(ctx, &map, &pairs[2 * from]);
            if (status == CN_OK) status = fn_out_item(&map, &built);
            item_release(ctx, &built);
        }
        from = to;
    }
    if (status == CN_OK) status = token_entries(ctx, &map, opts);
    return finish(&map, status, out);
}

static cn_status grouped(struct exec_ctx *ctx, const val_ref *args, uint32_t n, uint8_t mode, val_ref *out)
{
    if (fn_is_null(&args[0])) return null_result(out);
    if (args[0].tag != FMT_TAG_NODE && args[0].tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    uint32_t count = 0;
    val_ref *pairs = nullptr;
    CN_TRY(fn_element_entries(ctx, &args[0], mode, &count, &pairs));
    const struct value_opts plain = {.element = &args[0]};
    return grouped_map(ctx, pairs, count, args + 1, n - 1, &plain, out);
}

/* valueMap(element, tokens, unfold, keys...): the lowering passes the tokens and unfold bits before the keys. */
static cn_status fn_value_map(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    if (fn_is_null(&args[0])) return null_result(out);
    if (args[0].tag != FMT_TAG_NODE && args[0].tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    uint32_t count = 0;
    val_ref *pairs = nullptr;
    CN_TRY(fn_element_entries(ctx, &args[0], FN_ENTRY_VALUE, &count, &pairs));
    const struct value_opts opts = {.element = &args[0], .tokens = (uint8_t)args[1].u.i, .unfold = args[2].u.i != 0};
    return grouped_map(ctx, pairs, count, args + 3, n - 3, &opts, out);
}

static cn_status fn_property_map(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return grouped(ctx, args, n, FN_ENTRY_ITEM, out);
}

/* project() leaves out a key whose by() gave no value, which reaches the map as null. */
static cn_status fn_project_map(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct fn_iter iter = {0};
    struct fn_out map;
    val_ref key, value;
    if (fn_tag(&args[0]) != FMT_TAG_MAP) return fn_type_error(ctx);
    CN_TRY(fn_iter_open(&iter, ctx, &args[0]));
    fn_out_init(&map, ctx, FMT_TAG_MAP);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        bool keep = !fn_is_null(&value);
        if (!keep && n > 1) status = name_wanted(ctx, &key, args + 1, n - 1, &keep);
        if (status == CN_OK && keep) {
            status = key_out(ctx, &map, &key);
            if (status == CN_OK) status = fn_out_item(&map, &value);
        }
        item_release(ctx, &value);
        item_release(ctx, &key);
    }
    fn_iter_close(&iter);
    return finish(&map, status == CN_EOF ? CN_OK : status, out);
}

static cn_status vertex_map(struct exec_ctx *ctx, const val_ref *node, val_ref *out)
{
    const uint64_t ids[2] = {exec_u64_at(node->u.raw, 0), exec_u64_at(node->u.raw, 1)};
    const val_ref vertex = exec_element(FMT_TAG_NODE, ids, 2);
    val_ref label;
    CN_TRY(label_string(ctx, &vertex, &label));
    val_ref id;
    CN_TRY(element_id(ctx, &vertex, &id));
    val_ref pairs[4] = {{.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"~id", 3}}, id,
                        {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"~label", 6}}, label};
    return exec_value_map(ctx, pairs, 2, out);
}

static cn_status fn_element_map(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    if (fn_is_null(&args[0])) return null_result(out);
    if (args[0].tag != FMT_TAG_NODE && args[0].tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    const bool edge = args[0].tag == FMT_TAG_RELATIONSHIP;
    uint32_t count = 0;
    val_ref *pairs = nullptr;
    CN_TRY(fn_element_entries(ctx, &args[0], FN_ENTRY_VALUE, &count, &pairs));
    const uint32_t extra = edge ? 4 : 2;
    const uint64_t want = (count + extra) * 2 * sizeof(val_ref) + alignof(val_ref);
    if (want > UINT32_MAX) return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "too many properties for one element");
    uint8_t *raw = nullptr;
    CN_TRY(exec_func_bytes(ctx, (uint32_t)want, &raw));
    val_ref *all = (val_ref *)(void *)(raw + (alignof(val_ref) - (uintptr_t)raw % alignof(val_ref)) % alignof(val_ref));
    uint32_t m = 0;
    cn_status status = CN_OK;
    for (uint32_t i = 0; status == CN_OK && i < count; i++) {
        bool wanted = false;
        status = name_wanted(ctx, &pairs[2 * i], args + 1, n - 1, &wanted);
        if (status == CN_OK && wanted) {
            all[2 * m] = pairs[2 * i];
            all[2 * m + 1] = pairs[2 * i + 1];
            m++;
        }
    }
    if (status != CN_OK) return status;
    val_ref id_value, label;
    CN_TRY(element_id(ctx, &args[0], &id_value));
    CN_TRY(label_string(ctx, &args[0], &label));
    all[2 * m] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"~id", 3}};
    all[2 * m + 1] = id_value;
    all[2 * m + 2] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"~label", 6}};
    all[2 * m + 3] = label;
    m += 2;
    if (edge) {
        const uint64_t from_ids[2] = {exec_u64_at(args[0].u.raw, 0), exec_u64_at(args[0].u.raw, 1)};
        const uint64_t to_ids[2] = {exec_u64_at(args[0].u.raw, 0), exec_u64_at(args[0].u.raw, 3)};
        const val_ref from = exec_element(FMT_TAG_NODE, from_ids, 2), to = exec_element(FMT_TAG_NODE, to_ids, 2);
        all[2 * m] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"~in", 3}};
        CN_TRY(vertex_map(ctx, &to, &all[2 * m + 1]));
        all[2 * m + 2] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"~out", 4}};
        CN_TRY(vertex_map(ctx, &from, &all[2 * m + 3]));
        m += 2;
    }
    return exec_value_map(ctx, all, m, out);
}

struct label_want {
    struct exec_ctx *ctx;
    const val_ref *want;
    bool found;
};

static cn_status label_wanted(void *arg, uint64_t label)
{
    struct label_want *find = arg;
    val_ref name;
    bool same = false;
    CN_TRY(fn_element_name(find->ctx, FMT_NAME_LABEL, label, &name));
    CN_TRY(text_equal(find->ctx, &name, find->want, &same));
    find->found = find->found || same;
    return CN_OK;
}

/* A label test is membership: a node holds each of its labels, a relationship its type. */
static cn_status label_holds(struct exec_ctx *ctx, const val_ref *element, const val_ref *want, bool *holds)
{
    if (element->tag == FMT_TAG_RELATIONSHIP) {
        val_ref name;
        CN_TRY(fn_element_name(ctx, FMT_NAME_RTYPE, exec_u64_at(element->u.raw, 2), &name));
        return text_equal(ctx, &name, want, holds);
    }
    struct label_want find = {ctx, want, false};
    CN_TRY(fn_element_labels(ctx, element, label_wanted, &find));
    *holds = find.found;
    return CN_OK;
}

static cn_status key_is(struct exec_ctx *ctx, const val_ref *key, const char *word, bool *same)
{
    const val_ref literal = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)word, strlen(word)}};
    return text_equal(ctx, key, &literal, same);
}

/* One key of a mergeV or mergeE map holds for the element: ~id, ~label, ~out and ~in (the lowering's token keys), or a
 * property of that name equal to the value. A node has no endpoints, so ~out and ~in do not hold for one. */
static cn_status key_holds(struct exec_ctx *ctx, const val_ref *element, const val_ref *key, const val_ref *value,
                           bool *holds)
{
    const bool edge = element->tag == FMT_TAG_RELATIONSHIP;
    bool is = false;
    CN_TRY(key_is(ctx, key, "~id", &is));
    if (is) {
        val_ref id;
        const val_ref want = id_value_of(value);
        CN_TRY(element_id(ctx, element, &id));
        return equal_values(ctx, &id, &want, holds);
    }
    CN_TRY(key_is(ctx, key, "~label", &is));
    if (is) return label_holds(ctx, element, value, holds);
    bool out = false, in = false;
    CN_TRY(key_is(ctx, key, "~out", &out));
    CN_TRY(key_is(ctx, key, "~in", &in));
    if (out || in) {
        if (!edge) {
            *holds = false;
            return CN_OK;
        }
        const val_ref end = exec_element(
            FMT_TAG_NODE, (const uint64_t[]){exec_u64_at(element->u.raw, 0), exec_u64_at(element->u.raw, out ? 1 : 3)}, 2);
        if (value->tag == FMT_TAG_NODE) {
            *holds = exec_u64_at(value->u.raw, 1) == exec_u64_at(end.u.raw, 1);
            return CN_OK;
        }
        val_ref id;
        const val_ref want = id_value_of(value);
        CN_TRY(element_id(ctx, &end, &id));
        return equal_values(ctx, &id, &want, holds);
    }
    uint32_t n = 0;
    val_ref *pairs = nullptr;
    CN_TRY(fn_element_entries(ctx, element, FN_ENTRY_VALUE, &n, &pairs));
    *holds = false;
    for (uint32_t i = 0; i < n && !*holds; i++) {
        bool same = false;
        CN_TRY(text_equal(ctx, &pairs[2 * i], key, &same));
        if (same) CN_TRY(equal_values(ctx, &pairs[2 * i + 1], value, holds));
    }
    return CN_OK;
}

/* mergeV:match and mergeE:match: the element holds every key of the map, so the Merge finds it; a null map is empty. */
static cn_status fn_merge_match(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag != FMT_TAG_NODE && args[0].tag != FMT_TAG_RELATIONSHIP) return fn_type_error(ctx);
    if (fn_is_null(&args[1])) {
        *out = bool_value(true);
        return CN_OK;
    }
    if (fn_tag(&args[1]) != FMT_TAG_MAP) return fn_type_error(ctx);
    struct fn_iter iter = {0};
    CN_TRY(fn_iter_open(&iter, ctx, &args[1]));
    bool holds = true;
    cn_status status = CN_OK;
    while (holds && status == CN_OK) {
        val_ref key, value;
        status = fn_iter_next(&iter, &key, &value);
        if (status != CN_OK) break;
        status = key_holds(ctx, &args[0], &key, &value, &holds);
        item_release(ctx, &key);
        item_release(ctx, &value);
    }
    fn_iter_close(&iter);
    if (status == CN_EOF) status = CN_OK;
    if (status == CN_OK) *out = bool_value(holds);
    return status;
}

/* The merge maps of mergeV() and mergeE(): the lowering's token keys (~id, ~label, ~out, ~in) beside properties. */
static cn_status merge_map_of(struct exec_ctx *ctx, const val_ref *map, val_ref *out)
{
    if (fn_is_null(map)) return exec_value_map(ctx, nullptr, 0, out);
    if (fn_tag(map) != FMT_TAG_MAP) return fn_type_error(ctx);
    *out = *map;
    return CN_OK;
}

/* The value of the key word in map, and whether the map has it; the caller releases the value. */
static cn_status merge_find(struct exec_ctx *ctx, const val_ref *map, const char *word, val_ref *value, bool *found)
{
    struct fn_iter iter = {0};
    val_ref key;
    *found = false;
    *value = null_value();
    CN_TRY(fn_iter_open(&iter, ctx, map));
    cn_status status = CN_OK;
    while (!*found && (status = fn_iter_next(&iter, &key, value)) == CN_OK) {
        status = key_is(ctx, &key, word, found);
        item_release(ctx, &key);
        if (!*found) item_release(ctx, value);
        if (status != CN_OK) break;
    }
    fn_iter_close(&iter);
    if (!*found) *value = null_value();
    return status == CN_EOF ? CN_OK : status;
}

static bool token_key(const val_ref *key)
{
    return key->tag == FMT_TAG_STRING && key->u.s.len > 0 && key->u.s.ptr[0] == '~';
}

/* The map without the entries whose key passes drop, in order. */
static cn_status merge_filter(struct exec_ctx *ctx, const val_ref *map, bool (*drop)(struct exec_ctx *, const val_ref *),
                              val_ref *out)
{
    struct fn_iter iter = {0};
    struct fn_out result;
    val_ref key, value;
    CN_TRY(fn_iter_open(&iter, ctx, map));
    fn_out_init(&result, ctx, FMT_TAG_MAP);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        if (key.tag != FMT_TAG_STRING) status = fn_type_error(ctx);
        if (status == CN_OK && !drop(ctx, &key)) status = fn_out_key(&result, key.u.s.ptr, key.u.s.len);
        if (status == CN_OK && !drop(ctx, &key)) status = fn_out_item(&result, &value);
        item_release(ctx, &key);
        item_release(ctx, &value);
    }
    fn_iter_close(&iter);
    return finish(&result, status == CN_EOF ? CN_OK : status, out);
}

static bool end_alias(struct exec_ctx *ctx, const val_ref *key)
{
    bool from = false, to = false;
    return (key_is(ctx, key, "~from", &from) == CN_OK && from) || (key_is(ctx, key, "~to", &to) == CN_OK && to);
}

/* An end of a mergeE map: an outV or inV placeholder takes the option's value, whose ~id stands for its vertex. */
static cn_status merge_end_value(struct exec_ctx *ctx, const val_ref *value, const val_ref *outv, const val_ref *inv,
                                 val_ref *out)
{
    bool is_out = false, is_in = false, found = false;
    *out = *value;
    if (value->tag != FMT_TAG_STRING) return CN_OK;
    CN_TRY(key_is(ctx, value, "outV", &is_out));
    CN_TRY(key_is(ctx, value, "inV", &is_in));
    if (!is_out && !is_in) return CN_OK;
    *out = is_out ? *outv : *inv;
    if (fn_tag(out) != FMT_TAG_MAP) return CN_OK;
    val_ref id;
    CN_TRY(merge_find(ctx, out, "~id", &id, &found));
    *out = id;
    return CN_OK;
}

/* merge:ends(map, outV, inV): Direction.from and to read as out and in, and the outV and inV placeholders as the
 * option(outV) and option(inV) values. A null map stays null. */
static cn_status fn_merge_ends(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (fn_is_null(&args[0])) {
        *out = null_value();
        return CN_OK;
    }
    if (fn_tag(&args[0]) != FMT_TAG_MAP) return fn_type_error(ctx);
    static const char *const keys[2][2] = {{"~out", "~from"}, {"~in", "~to"}};
    val_ref pairs[4];
    uint32_t n = 0;
    for (uint32_t side = 0; side < 2; side++) {
        val_ref value;
        bool found = false;
        CN_TRY(merge_find(ctx, &args[0], keys[side][0], &value, &found));
        if (!found) CN_TRY(merge_find(ctx, &args[0], keys[side][1], &value, &found));
        if (!found) continue;
        pairs[2 * n] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)keys[side][0], strlen(keys[side][0])}};
        CN_TRY(merge_end_value(ctx, &value, &args[1], &args[2], &pairs[2 * n + 1]));
        n++;
    }
    val_ref base, ends;
    CN_TRY(merge_filter(ctx, &args[0], end_alias, &base));
    CN_TRY(exec_value_map(ctx, pairs, n, &ends));
    return exec_value_map_join(ctx, &base, &ends, out);
}

/* merge:union(search, onCreate): what a created element gets, onCreate's entries over the search's. */
static cn_status fn_merge_union(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref search, create;
    CN_TRY(merge_map_of(ctx, &args[0], &search));
    CN_TRY(merge_map_of(ctx, &args[1], &create));
    return exec_value_map_join(ctx, &search, &create, out);
}

/* option:onCreate(search, onCreate): their union, when onCreate gives no key of the search another value. */
static cn_status fn_option_on_create(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    val_ref search, create, key, value;
    struct fn_iter iter = {0};
    CN_TRY(merge_map_of(ctx, &args[0], &search));
    CN_TRY(merge_map_of(ctx, &args[1], &create));
    CN_TRY(fn_iter_open(&iter, ctx, &create));
    cn_status status = CN_OK;
    bool clash = false;
    while (!clash && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        val_ref have;
        bool found = false, same = false;
        if (key.tag == FMT_TAG_STRING) {
            char word[FMT_INLINE_VALUE_MAX + 1];
            size_t len = key.u.s.len < sizeof word - 1 ? key.u.s.len : sizeof word - 1;
            memcpy(word, key.u.s.ptr, len);
            word[len] = 0;
            status = merge_find(ctx, &search, word, &have, &found);
            if (status == CN_OK && found) status = equal_values(ctx, &have, &value, &same);
            if (found) item_release(ctx, &have);
        }
        clash = status == CN_OK && found && !same;
        item_release(ctx, &key);
        item_release(ctx, &value);
        if (status != CN_OK) break;
    }
    fn_iter_close(&iter);
    if (status != CN_OK && status != CN_EOF) return status;
    if (clash) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
    return exec_value_map_join(ctx, &search, &create, out);
}

/* mergeE:outV and mergeE:inV: the map of the edge to create names that end. */
static cn_status merge_end_given(struct exec_ctx *ctx, const val_ref *map, const char *word, val_ref *out)
{
    val_ref value;
    bool found = false;
    CN_TRY(merge_find(ctx, map, word, &value, &found));
    item_release(ctx, &value);
    if (!found || fn_is_null(&value)) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
    *out = *map;
    return CN_OK;
}

static cn_status fn_mergee_outv(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return merge_end_given(ctx, &args[0], "~out", out);
}

static cn_status fn_mergee_inv(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return merge_end_given(ctx, &args[0], "~in", out);
}

static cn_status vertex_seen(void *, uint64_t)
{
    return CN_OK;
}

/* The vertex of graph an id names: the one whose user-supplied id it is, else the one with that id of its own. */
static cn_status vertex_named(struct exec_ctx *ctx, uint64_t graph, const val_ref *id, uint64_t *node, bool *found)
{
    struct store_owner owner;
    const val_ref given = id_value_of(id);
    *found = false;
    if (id->tag == FMT_TAG_NODE) {
        owner = (struct store_owner){.kind = FMT_TAG_NODE, .graph = graph, .node = exec_u64_at(id->u.raw, 1)};
    } else {
        CN_TRY(store_userid_find(ctx->txn, graph, FMT_TAG_NODE, &given, found, &owner));
        if (*found) {
            *node = owner.node;
            return CN_OK;
        }
        if (given.tag != FMT_TAG_INTEGER || given.u.i < 0) return CN_OK;
        owner = (struct store_owner){.kind = FMT_TAG_NODE, .graph = graph, .node = (uint64_t)given.u.i};
    }
    cn_status status = store_element_labels(ctx->txn, &owner, vertex_seen, nullptr);
    if (status == CN_ERR_ENTITY_NOT_FOUND) return CN_OK;
    CN_TRY(status);
    *node = owner.node;
    *found = true;
    return CN_OK;
}

/* mergeE:id(map, graph): each end is a vertex of the graph, or the id of one. */
static cn_status fn_mergee_id(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    static const char *const ends[] = {"~out", "~in"};
    for (uint32_t side = 0; side < 2; side++) {
        val_ref value;
        bool found = false;
        uint64_t node = 0;
        CN_TRY(merge_find(ctx, &args[0], ends[side], &value, &found));
        cn_status status = vertex_named(ctx, (uint64_t)args[1].u.i, &value, &node, &found);
        if (status == CN_OK && found) {
            item_release(ctx, &value);
            continue;
        }
        if (status != CN_OK) {
            item_release(ctx, &value);
            return status;
        }
        char text[24];
        int len = value.tag == FMT_TAG_INTEGER ? snprintf(text, sizeof text, "%lld", (long long)value.u.i) : 0;
        cn_slice id = {(const uint8_t *)text, len > 0 ? (size_t)len : 0};
        if (value.tag == FMT_TAG_STRING) id = value.u.s;
        status = exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, &id, 1);
        item_release(ctx, &value);
        return status;
    }
    *out = args[0];
    return CN_OK;
}

/* merge:label(map, default): the label of the element to create, the default when the map names none. */
static cn_status fn_merge_label(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    bool found = false;
    CN_TRY(merge_find(ctx, &args[0], "~label", out, &found));
    if (!found) *out = args[1];
    if (fn_is_null(out)) return fn_value_error(ctx);
    if (fn_tag(out) != FMT_TAG_STRING) return fn_type_error(ctx);
    return CN_OK;
}

/* merge:end(map, end, graph): the vertex at that end, from a vertex or its id; null when the map names none. */
static cn_status fn_merge_end(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    char word[8];
    size_t len = args[1].u.s.len < sizeof word - 1 ? args[1].u.s.len : sizeof word - 1;
    memcpy(word, args[1].u.s.ptr, len);
    word[len] = 0;
    val_ref value;
    bool found = false;
    CN_TRY(merge_find(ctx, &args[0], word, &value, &found));
    *out = null_value();
    uint64_t node = 0;
    cn_status status = value.tag == FMT_TAG_NULL ? CN_OK
                                                 : vertex_named(ctx, (uint64_t)args[2].u.i, &value, &node, &found);
    if (status == CN_OK && found && value.tag != FMT_TAG_NULL)
        *out = exec_element(FMT_TAG_NODE, (const uint64_t[]){(uint64_t)args[2].u.i, node}, 2);
    item_release(ctx, &value);
    return status;
}

/* merge:props(map): the properties of the element to create, without the token keys; ~id is its @id (06-model.md). */
static cn_status fn_merge_props(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_iter iter = {0};
    struct fn_out result;
    val_ref map, key, value;
    CN_TRY(merge_map_of(ctx, &args[0], &map));
    CN_TRY(fn_iter_open(&iter, ctx, &map));
    fn_out_init(&result, ctx, FMT_TAG_MAP);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        bool id = false;
        if (key.tag != FMT_TAG_STRING) status = fn_type_error(ctx);
        if (status == CN_OK) status = key_is(ctx, &key, "~id", &id);
        if (status == CN_OK && id) status = fn_out_key(&result, (const uint8_t *)"@id", 3);
        if (status == CN_OK && !id && !token_key(&key)) status = fn_out_key(&result, key.u.s.ptr, key.u.s.len);
        const val_ref given = id_value_of(&value);
        if (status == CN_OK && (id || !token_key(&key))) status = fn_out_item(&result, &given);
        item_release(ctx, &key);
        item_release(ctx, &value);
    }
    fn_iter_close(&iter);
    return finish(&result, status == CN_EOF ? CN_OK : status, out);
}

/* id:given(value): ids as the user gave them, as they compare with an element's id; a list maps its items. */
static cn_status fn_id_given(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_iter iter = {0};
    struct fn_out result;
    val_ref key, item;
    if (fn_tag(&args[0]) != FMT_TAG_LIST) {
        *out = id_value_of(&args[0]);
        return CN_OK;
    }
    CN_TRY(list_open(ctx, &args[0], &iter));
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        const val_ref given = id_value_of(&item);
        status = fn_out_item(&result, &given);
        item_release(ctx, &item);
    }
    fn_iter_close(&iter);
    return finish(&result, status == CN_EOF ? CN_OK : status, out);
}

/* property:hidden(map): onMatch's properties; a token key is a hidden key no property takes. */
static cn_status fn_property_hidden(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    struct fn_iter iter = {0};
    val_ref key, value;
    CN_TRY(merge_map_of(ctx, &args[0], out));
    CN_TRY(fn_iter_open(&iter, ctx, out));
    cn_status status = CN_OK;
    while ((status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        item_release(ctx, &value);
        if (!token_key(&key)) continue;
        fn_iter_close(&iter);
        return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, &key.u.s, 1);
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

/* property:label(label): the label of a merged element; a label in the token namespace is refused. */
static cn_status fn_property_label(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (token_key(&args[0])) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, &args[0].u.s, 1);
    *out = args[0];
    return CN_OK;
}

/* property:set(map) or property:set(key, value): a null value or an empty map writes nothing. Any other value would
 * be a multi-property, which the write does not take yet. */
static cn_status fn_property_set(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    const val_ref *value = &args[n - 1];
    if (value->tag != FMT_TAG_NULL) {
        struct fn_iter iter = {0};
        val_ref key, item;
        bool empty = false;
        if (n == 2 && value->tag == FMT_TAG_MAP) {
            CN_TRY(fn_iter_open(&iter, ctx, value));
            cn_status status = fn_iter_next(&iter, &key, &item);
            fn_iter_close(&iter);
            if (status == CN_OK) item_release(ctx, &item);
            if (status != CN_OK && status != CN_EOF) return status;
            empty = status == CN_EOF;
        }
        if (!empty)
            return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0,
                                  "a set-valued property with a value is a multi-property, which is not supported yet");
    }
    *out = *value;
    return CN_OK;
}

/* Each :local row binds this wrapper to a registry scalar of Gremlin, applied to every item in order. */
/* The scalar function on one item; the step's other arguments are passed as they are. */
static cn_status local_item(struct exec_ctx *ctx, const struct func_entry *entry, exec_func_fn *fn,
                            const val_ref *args, uint32_t n, const val_ref *item, val_ref *value)
{
    val_ref call[3] = {*item, n > 1 ? args[1] : *item, n > 2 ? args[2] : *item};
    *value = null_value();
    if ((entry->flags & FUNC_NULL_IN_NULL_OUT) && fn_is_null(item)) return CN_OK;
    return fn(ctx, call, n, value);
}

/* With Scope.local a value that is not a list is its own only item. */
static cn_status map_local(struct exec_ctx *ctx, const val_ref *args, uint32_t n, const char *name, val_ref *out)
{
    const struct func_entry *entry = nullptr;
    struct fn_iter iter = {0};
    val_ref key, item;
    CN_TRY(exec_func_find(ctx->funcs, 4, (cn_slice){(const uint8_t *)name, strlen(name)}, n, &entry));
    // NOLINTNEXTLINE(performance-no-int-to-ptr): impl holds the function pointer
    exec_func_fn *fn = (exec_func_fn *)(uintptr_t)entry->impl;
    if (!is_collection(&args[0])) return local_item(ctx, entry, fn, args, n, &args[0], out);
    CN_TRY(list_open(ctx, &args[0], &iter));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        val_ref value = null_value();
        status = local_item(ctx, entry, fn, args, n, &item, &value);
        if (status == CN_OK) status = fn_out_item(&result, &value);
        item_release(ctx, &item);
    }
    fn_iter_close(&iter);
    return finish(&result, status == CN_EOF ? CN_OK : status, out);
}

#define LOCAL(fn, name)                                                                                                \
    static cn_status fn(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)                           \
    {                                                                                                                  \
        return map_local(ctx, args, n, name, out);                                                                     \
    }

LOCAL(local_as_string, "asString")
LOCAL(local_as_bool, "asBool")
LOCAL(local_as_number, "asNumber")
LOCAL(local_substring, "substring")
LOCAL(local_replace, "replace")
LOCAL(local_split, "split")
LOCAL(local_length, "length")
LOCAL(local_reverse, "reverse")
LOCAL(local_trim, "trim")
LOCAL(local_ltrim, "ltrim")
LOCAL(local_rtrim, "rtrim")
LOCAL(local_to_lower, "toLower")
LOCAL(local_to_upper, "toUpper")

#define ROW(fname, fn, low, high, arg0, result, rule, bits)                                                            \
    {.name = (fname),                                                                                                  \
     .impl = (const void *)(uintptr_t)(fn),    \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = GR,                                                                                                      \
     .arg_types = {(arg0)},                                                                                            \
     .result_types = (result) | T_NULL,                                                                                \
     .argc_min = (low),                                                                                                \
     .argc_max = (high),                                                                                               \
     .kind = FUNC_SCALAR,                                                                                              \
     .error_rule = (rule),                                                                                             \
     .flags = (bits)}

static const struct func_entry rows[] = {
    ROW("asString", fn_as_string, 1, 1, T_ANY, T_STR, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("asBool", fn_as_bool, 1, 1, T_ANY, T_BOOL, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("asNumber", fn_as_number, 1, 1, T_ANY, T_NUM, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("concat", fn_concat, 1, UINT16_MAX, T_ANY, T_STR, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("conjoin", fn_conjoin, 2, 2, T_LIST, T_STR, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("substring", fn_substring_g, 2, 3, T_STR, T_STR, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("containing", fn_containing, 2, 2, T_STR, T_BOOL, FUNC_ERR_NEVER, DET),
    ROW("notContaining", fn_not_containing, 2, 2, T_STR, T_BOOL, FUNC_ERR_NEVER, DET),
    ROW("regex", fn_regex, 2, 2, T_STR, T_BOOL, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("notRegex", fn_not_regex, 2, 2, T_STR, T_BOOL, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("startingWith", fn_starting_with, 2, 2, T_STR, T_BOOL, FUNC_ERR_NEVER, DET),
    ROW("notStartingWith", fn_not_starting_with, 2, 2, T_STR, T_BOOL, FUNC_ERR_NEVER, DET),
    ROW("endingWith", fn_ending_with, 2, 2, T_STR, T_BOOL, FUNC_ERR_NEVER, DET),
    ROW("notEndingWith", fn_not_ending_with, 2, 2, T_STR, T_BOOL, FUNC_ERR_NEVER, DET),
    ROW("index", fn_index, 1, 3, T_ANY, T_LIST | T_MAP, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("tree", fn_tree, 1, 1, T_LIST, T_MAP, FUNC_ERR_ON_ARGUMENT, FUNC_DETERMINISTIC | NN),
    ROW("combine", fn_combine, 3, 3, T_LIST | T_SET, T_LIST, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("difference", fn_difference, 3, 3, T_LIST | T_SET, T_LIST | T_SET, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("disjunct", fn_disjunct, 3, 3, T_LIST | T_SET, T_LIST | T_SET, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("intersect", fn_intersect, 3, 3, T_LIST | T_SET, T_LIST | T_SET, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("merge", fn_merge, 3, 3, T_LIST | T_MAP | T_SET, T_LIST | T_MAP | T_SET, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("product", fn_product, 3, 3, T_LIST | T_SET, T_LIST, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("unfold", fn_unfold, 1, 1, T_ANY, T_LIST, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("outV", fn_out_v, 1, 1, T_REL, T_NODE, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("inV", fn_in_v, 1, 1, T_REL, T_NODE, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("bothV", fn_both_v, 1, 1, T_REL, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("otherV", fn_other_v, 2, 2, T_REL, T_NODE, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("id", fn_gr_id, 1, 1, T_NODE | T_REL, T_ANY, FUNC_ERR_ON_ARGUMENT, NN),
    ROW("id:given", fn_id_given, 1, 1, T_ANY, T_ANY, FUNC_ERR_NEVER, DET | NN),
    ROW("label", fn_label, 1, 1, T_NODE | T_REL | T_PROP, T_STR, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("key", fn_key, 1, 1, T_PROP, T_STR, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("value", fn_value, 1, 1, T_PROP, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("value:key", fn_value_key, 1, 1, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("element", fn_element_of, 1, 1, T_PROP | T_NODE | T_REL, T_NODE | T_REL, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("values", fn_values, 1, UINT16_MAX, T_NODE | T_REL, T_LIST, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("properties", fn_properties_of, 1, UINT16_MAX, T_NODE | T_REL, T_LIST, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("valueMap", fn_value_map, 3, UINT16_MAX, T_NODE | T_REL, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("propertyMap", fn_property_map, 1, UINT16_MAX, T_NODE | T_REL, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("elementMap", fn_element_map, 1, UINT16_MAX, T_NODE | T_REL, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("project:map", fn_project_map, 1, UINT16_MAX, T_MAP, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("mergeV:match", fn_merge_match, 2, 2, T_NODE | T_REL, T_BOOL, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("mergeE:match", fn_merge_match, 2, 2, T_NODE | T_REL, T_BOOL, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("merge:ends", fn_merge_ends, 3, 3, T_ANY, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("merge:union", fn_merge_union, 2, 2, T_ANY, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("option:onCreate", fn_option_on_create, 2, 2, T_ANY, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("mergeE:outV", fn_mergee_outv, 1, 1, T_MAP, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("mergeE:inV", fn_mergee_inv, 1, 1, T_MAP, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("mergeE:id", fn_mergee_id, 2, 2, T_MAP, T_MAP, FUNC_ERR_ON_ARGUMENT, 0),
    ROW("merge:label", fn_merge_label, 2, 2, T_MAP, T_STR, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("merge:end", fn_merge_end, 3, 3, T_MAP, T_NODE, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("merge:props", fn_merge_props, 1, 1, T_ANY, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("property:hidden", fn_property_hidden, 1, 1, T_ANY, T_MAP, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("property:label", fn_property_label, 1, 1, T_STR, T_STR, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("property:set", fn_property_set, 2, 3, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("asString:local", local_as_string, 1, 1, T_ANY, T_LIST, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("asBool:local", local_as_bool, 1, 1, T_ANY, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("asNumber:local", local_as_number, 1, 1, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("substring:local", local_substring, 2, 3, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("replace:local", local_replace, 3, 3, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("split:local", local_split, 2, 2, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("length:local", local_length, 1, 1, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("reverse:local", local_reverse, 1, 1, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("trim:local", local_trim, 1, 1, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("ltrim:local", local_ltrim, 1, 1, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("rtrim:local", local_rtrim, 1, 1, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("toLower:local", local_to_lower, 1, 1, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("toUpper:local", local_to_upper, 1, 1, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("select:keys", fn_select_keys, 1, 2, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("select:values", fn_select_values, 1, 2, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("select:has", fn_select_has, 2, 2, T_ANY, T_BOOL, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("cap:reduce", fn_cap_reduce, 3, 4, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("coin", fn_coin, 2, 4, T_ANY, T_BOOL, FUNC_ERR_ON_ARGUMENT, RANDOM),
    ROW("simplePath", fn_simple_path, 1, 1, T_LIST, T_BOOL, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("path:labels", fn_path_labels, 1, UINT16_MAX, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("cyclicPath", fn_cyclic_path, 1, 1, T_LIST, T_BOOL, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("operator", fn_operator, 3, 3, T_STR, T_ANY, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("math", fn_math, 2, 2, T_STR, T_FLOAT, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("count:local", fn_count_local, 1, 1, T_ANY, T_INT, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("sum:local", fn_sum_local, 1, 1, T_ANY, T_NUM | 1u << FMT_TAG_DECIMAL, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("list:only", fn_list_only, 1, 1, T_ANY, T_LIST | T_NULL, FUNC_ERR_ON_ARGUMENT, DET),
    ROW("mean:local", fn_mean_local, 1, 1, T_ANY, T_FLOAT, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("min:local", fn_min_local, 1, 1, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("max:local", fn_max_local, 1, 1, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("dedup:local", fn_dedup_local, 1, 1, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("dedup:rows", fn_dedup_rows, 2, 2, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("limit:local", fn_limit_local, 2, 2, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("skip:local", fn_skip_local, 2, 2, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("range:local", fn_range_local, 3, 3, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("tail:local", fn_tail_local, 2, 2, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("sample:local", fn_sample_local, 2, 4, T_ANY, T_ANY, FUNC_ERR_ON_ARGUMENT, RANDOM | NN),
    ROW("hashmap:order", fn_hashmap_order, 1, 1, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, DET | NN),
    ROW("shuffle", fn_shuffle, 3, 3, T_LIST, T_LIST, FUNC_ERR_ON_ARGUMENT, FUNC_READS_RANDOM),
};

const struct func_entry *exec_fn_gremlin_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
