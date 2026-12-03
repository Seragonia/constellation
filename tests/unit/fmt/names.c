/* KS_NAMES keys: names and id sets round trip, order as their values, and refuse what a writer would not produce. */
#include <string.h>

#include "cn_test.h"
#include "fmt.h"

static uint32_t name_key(uint8_t kind, const char *name, uint32_t len, uint8_t *key)
{
    base_wcursor cur = {key, key + 64};
    bool ok = fmt_names_key_encode_name(kind, (cn_slice){(const uint8_t *)name, len}, &cur);
    CN_ASSERT(ok);
    return (uint32_t)(cur.p - key);
}

static uint32_t set_key(uint8_t kind, const uint64_t *ids, uint32_t n, uint8_t *key)
{
    base_wcursor cur = {key, key + 64};
    bool ok = fmt_names_key_encode_set(kind, ids, n, &cur);
    CN_ASSERT(ok);
    return (uint32_t)(cur.p - key);
}

static int order(const uint8_t *left, uint32_t left_len, const uint8_t *right, uint32_t right_len)
{
    int diff = memcmp(left, right, left_len < right_len ? left_len : right_len);
    return diff != 0 ? diff : left_len < right_len ? -1 : left_len > right_len;
}

static bool decodes(const uint8_t *key, uint32_t len, uint8_t kind, uint32_t n_ids)
{
    base_cursor cur = {key, key + len};
    struct fmt_names_key out;
    return fmt_names_key_decode(&cur, &out) && cur.p == key + len && out.kind == kind && out.n_ids == n_ids &&
           out.component.ptr == key + 3 && out.component.len == len - 3;
}

CN_TEST(u_fmt_names_key)
{
    static uint8_t keys[8][64];
    uint32_t len[8];
    // Names in byte order, a 0x00 byte and a prefix included.
    static const struct {
        const char *text;
        uint32_t len;
    } names[] = {{"", 0}, {"a", 1}, {"a\0", 2}, {"a\0b", 3}, {"ab", 2}, {"\xC3\xA9", 2}};
    for (uint32_t i = 0; i < 6; i++) {
        len[i] = name_key(FMT_NAME_PROPERTY, names[i].text, names[i].len, keys[i]);
        CN_CHECK(decodes(keys[i], len[i], FMT_NAME_PROPERTY, 0));
        if (i > 0) CN_CHECK(order(keys[i - 1], len[i - 1], keys[i], len[i]) < 0);
    }
    static const uint8_t a_nul[] = {0x03, 0x02, FMT_NAME_PROPERTY, 'a', 0x00, 0xFF, 0x00, 0x00};
    CN_CHECK(len[2] == sizeof a_nul && memcmp(keys[2], a_nul, sizeof a_nul) == 0);
    // Sets in list order; each kind keeps its own range.
    static const uint64_t one[] = {1};
    static const uint64_t one_two[] = {1, 2};
    static const uint64_t two[] = {2};
    static const uint64_t wide[] = {1, UINT64_MAX};
    len[0] = set_key(FMT_NAME_LABEL_SET, one, 0, keys[0]);
    len[1] = set_key(FMT_NAME_LABEL_SET, one, 1, keys[1]);
    len[2] = set_key(FMT_NAME_LABEL_SET, one_two, 2, keys[2]);
    len[3] = set_key(FMT_NAME_LABEL_SET, wide, 2, keys[3]);
    len[4] = set_key(FMT_NAME_LABEL_SET, two, 1, keys[4]);
    len[5] = set_key(FMT_NAME_PROP_SET, one, 0, keys[5]);
    static const uint32_t counts[] = {0, 1, 2, 2, 1, 0};
    for (uint32_t i = 0; i < 6; i++) {
        CN_CHECK(decodes(keys[i], len[i], i < 5 ? FMT_NAME_LABEL_SET : FMT_NAME_PROP_SET, counts[i]));
        if (i > 0) CN_CHECK(order(keys[i - 1], len[i - 1], keys[i], len[i]) < 0);
    }
    static const uint8_t one_two_bytes[] = {
        0x03, 0x02, FMT_NAME_LABEL_SET, 1, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 2, 0};
    CN_CHECK(len[2] == sizeof one_two_bytes && memcmp(keys[2], one_two_bytes, sizeof one_two_bytes) == 0);
    len[6] = name_key(FMT_NAME_LABEL, "z", 1, keys[6]);
    len[7] = name_key(FMT_NAME_RTYPE, "", 0, keys[7]);
    CN_CHECK(order(keys[6], len[6], keys[7], len[7]) < 0 && decodes(keys[7], len[7], FMT_NAME_RTYPE, 0));
    CN_CHECK(decodes(keys[6], len[6], FMT_NAME_LABEL, 0) && order(keys[7], len[7], keys[0], len[0]) < 0);
    // Constraint and index names come after every set.
    len[6] = name_key(FMT_NAME_SCHEMA, "a", 1, keys[6]);
    CN_CHECK(decodes(keys[6], len[6], FMT_NAME_SCHEMA, 0) && order(keys[5], len[5], keys[6], len[6]) < 0);
    // Encoders refuse the other form's kind, unknown kinds, broken UTF-8, unsorted ids and a short buffer.
    uint8_t buf[64];
    static const uint64_t down[] = {2, 1};
    static const uint64_t same[] = {1, 1};
    base_wcursor cur = {buf, buf + sizeof buf};
    cn_slice text = {(const uint8_t *)"a", 1};
    CN_CHECK(!fmt_names_key_encode_name(FMT_NAME_LABEL_SET, text, &cur) && !fmt_names_key_encode_name(0, text, &cur));
    CN_CHECK(!fmt_names_key_encode_name(FMT_NAME_SCHEMA + 1, text, &cur));
    CN_CHECK(!fmt_names_key_encode_name(FMT_NAME_GRAPH, (cn_slice){(const uint8_t *)"\xFF", 1}, &cur));
    CN_CHECK(!fmt_names_key_encode_set(FMT_NAME_GRAPH, one, 1, &cur));
    CN_CHECK(!fmt_names_key_encode_set(FMT_NAME_SCHEMA, one, 1, &cur));
    CN_CHECK(!fmt_names_key_encode_set(FMT_NAME_PROP_SET, down, 2, &cur));
    CN_CHECK(!fmt_names_key_encode_set(FMT_NAME_PROP_SET, same, 2, &cur) && cur.p == buf);
    base_wcursor tight = {buf, buf + len[1] - 1};
    CN_CHECK(!fmt_names_key_encode_set(FMT_NAME_LABEL_SET, one, 1, &tight) && tight.p == buf);
    tight = (base_wcursor){buf, buf + 5};
    CN_CHECK(!fmt_names_key_encode_name(FMT_NAME_LABEL, text, &tight) && tight.p == buf);
    // Decoders refuse every prefix, another keyspace, unknown kinds, a bad escape, a bad set marker, unsorted ids.
    for (uint32_t cut = 0; cut < len[2]; cut++) {
        base_cursor input = {keys[2], keys[2] + cut};
        struct fmt_names_key out;
        CN_CHECK(!fmt_names_key_decode(&input, &out) && input.p == keys[2]);
    }
    static const uint8_t bad[][12] = {
        {0x03, 0x03, FMT_NAME_LABEL, 0, 0},       {0x03, 0x02, 0, 0, 0},
        {0x03, 0x02, FMT_NAME_SCHEMA + 1, 0},     {0x03, 0x02, FMT_NAME_LABEL, 'a', 0, 1},
        {0x03, 0x02, FMT_NAME_LABEL, 0xC3, 0, 0}, {0x03, 0x02, FMT_NAME_LABEL_SET, 2, 0, 0, 0, 0, 0, 0, 0, 1},
    };
    static const uint32_t bad_len[] = {5, 5, 4, 6, 6, 12};
    for (uint32_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        base_cursor input = {bad[i], bad[i] + bad_len[i]};
        struct fmt_names_key out;
        CN_CHECK(!fmt_names_key_decode(&input, &out) && input.p == bad[i] && out.kind == 0);
    }
    uint8_t unsorted[64];
    memcpy(unsorted, keys[2], len[2]);
    unsorted[11] = 3;
    base_cursor input = {unsorted, unsorted + len[2]};
    struct fmt_names_key out;
    CN_CHECK(!fmt_names_key_decode(&input, &out));
    unsorted[11] = 1;
    unsorted[20] = 1;
    input = (base_cursor){unsorted, unsorted + len[2]};
    CN_CHECK(!fmt_names_key_decode(&input, &out));
}
