/* Decoding: path bodies and items nested in containers are checked as whole values are. */
#include <string.h>

#include "cn_test.h"
#include "val_lit.h"

struct bytes {
    uint8_t b[1100];
    uint32_t len;
};

static void add(struct bytes *out, const void *src, uint32_t n)
{
    CN_ASSERT(out->len + n <= sizeof out->b);
    memcpy(out->b + out->len, src, n);
    out->len += n;
}

static void add_byte(struct bytes *out, uint8_t byte)
{
    add(out, &byte, 1);
}

static void add_text(struct bytes *out, const char *text)
{
    uint32_t len = 0;
    bool ok = lit_encode(text, out->b + out->len, (uint32_t)sizeof out->b - out->len, &len);
    CN_ASSERT(ok);
    out->len += len;
}

/* The tag, count and byte length heads around a body of items. */
static void add_container(struct bytes *out, uint8_t tag, uint64_t count, const struct bytes *body)
{
    uint8_t head[24];
    base_wcursor cur = {head, head + sizeof head};
    struct fmt_value_head value_head = {.count = count, .byte_len = body->len, .tag = tag};
    bool ok = fmt_value_head_encode(&value_head, &cur);
    CN_ASSERT(ok);
    add(out, head, (uint32_t)(cur.p - head));
    add(out, body->b, body->len);
}

/* A string-like value: the tag, the length, then the bytes as given. */
static void add_raw_string(struct bytes *out, uint8_t tag, const char *content, uint32_t len)
{
    add_byte(out, tag);
    add_byte(out, (uint8_t)len);
    add(out, content, len);
}

static void add_rdf_literal(struct bytes *out, const char *lexical, uint32_t lexical_len, const char *lang,
                            uint32_t lang_len, uint8_t direction)
{
    static const uint8_t datatype[8] = {9};
    add_raw_string(out, FMT_TAG_RDF_LITERAL, lexical, lexical_len);
    add(out, datatype, sizeof datatype);
    add_byte(out, (uint8_t)lang_len);
    add(out, lang, lang_len);
    add_byte(out, direction);
}

static bool decodes(const struct bytes *input)
{
    base_cursor cur = {input->b, input->b + input->len};
    val_ref value;
    bool ok = val_decode(&cur, &value);
    if (!ok) CN_ASSERT(cur.p == input->b && value.tag == 0);
    return ok && cur.p == cur.end;
}

/* One item inside a list and inside a set: both decode exactly when the item alone does. */
static bool nested_decodes(const struct bytes *item)
{
    static struct bytes list;
    list.len = 0;
    static struct bytes set;
    set.len = 0;
    add_container(&list, FMT_TAG_LIST, 1, item);
    add_container(&set, FMT_TAG_SET, 1, item);
    bool alone = decodes(item);
    CN_ASSERT(decodes(&list) == alone && decodes(&set) == alone);
    return alone;
}

CN_TEST(u_val_path_body)
{
    static const char *const good = "P(N(1,1) R(1,1,7,2,0) N(1,2) <R(1,3,7,2,0) N(1,3))";
    static struct bytes path;
    path.len = 0;
    add_text(&path, good);
    CN_CHECK(nested_decodes(&path));
    // Step counts that disagree with the body: one more, one fewer.
    static struct bytes more;
    more = path;
    more.b[1]++;
    CN_CHECK(!decodes(&more));
    static struct bytes fewer;
    fewer = path;
    fewer.b[1]--;
    CN_CHECK(!decodes(&fewer));
    static struct bytes list;
    list.len = 0;
    add_container(&list, FMT_TAG_LIST, 1, &fewer);
    CN_CHECK(!decodes(&list));
    // Relationships that do not join their neighbours or leave the graph of the path, or a bad direction byte.
    static const char *const broken[] = {
        "P(N(1,1) R(1,1,7,2,0) N(1,3))", "P(N(1,1) R(1,2,7,1,0) N(1,2))", "P(N(1,1) <R(1,1,7,2,0) N(1,2))",
        "P(N(1,1) R(2,1,7,2,0) N(1,2))", "P(N(1,1) R(1,1,7,2,0) N(2,2))", "P(N(1,1) R(1,5,7,2,0) N(1,2))",
    };
    for (uint32_t i = 0; i < sizeof broken / sizeof broken[0]; i++) {
        static struct bytes bad;
        bad.len = 0;
        add_text(&bad, broken[i]);
        CN_CHECK(!nested_decodes(&bad));
    }
    static struct bytes direction;
    direction = path;
    direction.b[2 + 16 + 40] = 2;
    CN_CHECK(!nested_decodes(&direction));
    // One byte after the last part, inside a list that counts it.
    static struct bytes padded;
    padded = path;
    add_byte(&padded, 0);
    static struct bytes padded_list;
    padded_list.len = 0;
    add_container(&padded_list, FMT_TAG_LIST, 1, &padded);
    CN_CHECK(!decodes(&padded_list));
    // A path of one node, and a self-loop walked against its direction.
    static struct bytes single;
    single.len = 0;
    add_text(&single, "P(N(1,1))");
    CN_CHECK(nested_decodes(&single));
    static struct bytes loop;
    loop.len = 0;
    add_text(&loop, "P(N(1,1) <R(1,1,7,1,0) N(1,1))");
    CN_CHECK(nested_decodes(&loop));
    loop.b[2 + 16 + 40] = 2;
    CN_CHECK(!nested_decodes(&loop));
}

CN_TEST(u_val_nested_items)
{
    static struct bytes item;
    item.len = 0;
    // Strings and IRIs: valid UTF-8, then a stray continuation byte and a truncated sequence.
    static const uint8_t tags[] = {FMT_TAG_STRING, FMT_TAG_IRI};
    for (uint32_t i = 0; i < 2; i++) {
        item.len = 0;
        add_raw_string(&item, tags[i], "a\xC3\xA9", 3);
        CN_CHECK(nested_decodes(&item));
        item.len = 0;
        add_raw_string(&item, tags[i], "a\x80", 2);
        CN_CHECK(!nested_decodes(&item));
        item.len = 0;
        add_raw_string(&item, tags[i], "a\xC3", 2);
        CN_CHECK(!nested_decodes(&item));
    }
    // RDF literals: the lexical form and the language tag must be UTF-8, and a direction needs a language tag.
    item.len = 0;
    add_rdf_literal(&item, "chat", 4, "fr", 2, FMT_DIR_LTR);
    CN_CHECK(nested_decodes(&item));
    item.len = 0;
    add_rdf_literal(&item, "ch\xFF", 3, "fr", 2, FMT_DIR_NONE);
    CN_CHECK(!nested_decodes(&item));
    item.len = 0;
    add_rdf_literal(&item, "chat", 4, "f\xFF", 2, FMT_DIR_NONE);
    CN_CHECK(!nested_decodes(&item));
    item.len = 0;
    add_rdf_literal(&item, "chat", 4, "", 0, FMT_DIR_RTL);
    CN_CHECK(!nested_decodes(&item));
    item.len = 0;
    add_rdf_literal(&item, "chat", 4, "", 0, FMT_DIR_NONE);
    CN_CHECK(nested_decodes(&item));
    // Maps: keys in content order, each once and each UTF-8, in nested maps too.
    static const struct {
        const char *text;
        bool good;
    } maps[] = {
        {"{a: 1, b: 2}", true},          {"{a: 1, ab: 2, b: 3}", true}, {"{b: 1, a: 2}", false},
        {"{a: 1, a: 2}", false},         {"{ab: 1, a: 2}", false},      {"[{a: [{b: 1, a: 1}]}]", false},
        {"[{a: [{a: 1, b: 1}]}]", true},
    };
    for (uint32_t i = 0; i < sizeof maps / sizeof maps[0]; i++) {
        item.len = 0;
        add_text(&item, maps[i].text);
        CN_CHECK(nested_decodes(&item) == maps[i].good);
    }
    item.len = 0;
    add_text(&item, "{ab: 1}");
    CN_CHECK(nested_decodes(&item));
    item.b[item.len - 10] = 0xFF;
    CN_CHECK(!nested_decodes(&item));
    // Decimals are accepted only in canonical form, and MERGE_SUM only at the top.
    static const uint8_t five[] = {FMT_TAG_DECIMAL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 5, 0, 0, 0};
    static const uint8_t top_zero[] = {FMT_TAG_DECIMAL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 5, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t signed_zero[] = {FMT_TAG_DECIMAL, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    item.len = 0;
    add(&item, five, sizeof five);
    CN_CHECK(nested_decodes(&item));
    item.len = 0;
    add(&item, top_zero, sizeof top_zero);
    CN_CHECK(!nested_decodes(&item));
    item.len = 0;
    add(&item, signed_zero, sizeof signed_zero);
    CN_CHECK(!nested_decodes(&item));
    static const uint8_t merge_sum[17] = {FMT_TAG_MERGE_SUM};
    static struct bytes merge_list;
    item.len = 0;
    add(&item, merge_sum, sizeof merge_sum);
    CN_CHECK(decodes(&item));
    add_container(&merge_list, FMT_TAG_LIST, 1, &item);
    CN_CHECK(!decodes(&merge_list));
    // An inline value is at most 1,000 bytes. A longer one comes as a large-value reference.
    for (uint32_t content = 996; content <= 998; content++) {
        item.len = 0;
        add_byte(&item, FMT_TAG_STRING);
        add_byte(&item, (uint8_t)(0x80 | (content & 0x7F)));
        add_byte(&item, (uint8_t)(content >> 7));
        for (uint32_t i = 0; i < content; i++) add_byte(&item, 'a');
        CN_CHECK(decodes(&item) == (content <= 997));
    }
}
