/* val_mode_eq_is_key against val_equal and val_key over all tag pairs of a corpus, in all modes. */
#include <stdio.h>
#include <string.h>

#include "cn_test.h"
#include "val_lit.h"

static const char *const texts[] = {
    "true",
    "false",
    "0",
    "1",
    "-1",
    "1.0",
    "1.5",
    "-0.0",
    "0.0",
    "Inf",
    "d1.00",
    "d1",
    "d0",
    "d-2.5",
    "d0.1",
    "0.1",
    "9007199254740993",
    "9007199254740992.0",
    "''",
    "'a'",
    "'b'",
    "b'a'",
    "b'b'",
    "i'a'",
    "i'b'",
    "bn(1)",
    "bn(2)",
    "U(1,2)",
    "U(1,3)",
    "date(0)",
    "date(1)",
    "lt(5)",
    "t(0,3600)",
    "t(3600000000000,7200)",
    "ldt(0,0)",
    "dt(0,0,0)",
    "dt(-3600,0,3600)",
    "dt(0,0,3600)",
    "dur(0,1,0,0)",
    "dur(0,0,86400,0)",
    "dur(1,0,0,0)",
    "N(1,1)",
    "N(1,2)",
    "R(1,1,7,2,0)",
    "R(1,1,7,2,1)",
    "P(N(1,1))",
    "P(N(1,1) R(1,1,7,1,0) N(1,1))",
    "P(N(1,1) <R(1,1,7,1,0) N(1,1))",
    "L('a',5,'en',0)",
    "L('a',5,'fr',0)",
    "L('x',99,'',0)",
    "L('01',99,'',0)",
    "L('x',98,'',0)",
    "[]",
    "[1]",
    "[1.0]",
    "[d1]",
    "[null]",
    "[NaN]",
    "[1, null]",
    "[[1]]",
    "{}",
    "{a: 1}",
    "{a: 1.0}",
    "{a: null}",
    "{a: NaN}",
    "{b: 1}",
    "S[1]",
    "S[1.0]",
    "S[NaN]",
    "S[]",
    "S[null]",
};
enum { N_TEXTS = sizeof texts / sizeof texts[0], N_TAGS = 32, N_MODES = VAL_CMP_SPARQL_VALUE + 1 };

static struct val_ctx ctx;

/* "S[...]" is a set: the encoding of the list with the set tag, and its items already in key order. */
static val_ref value_of(const char *text, uint8_t *bytes)
{
    uint32_t len = 0;
    bool set = text[0] == 'S';
    bool ok = lit_encode(text + set, bytes, LIT_BYTES, &len);
    CN_ASSERT(ok);
    if (set) bytes[0] = FMT_TAG_SET;
    base_cursor cur = {bytes, bytes + len};
    val_ref out;
    ok = val_decode(&cur, &out);
    CN_ASSERT(ok);
    return out;
}

static bool key_of(uint8_t mode, const val_ref *value, uint8_t *key, uint32_t *len)
{
    struct test_sink sink = test_sink_of(key, LIT_BYTES);
    bool ok = val_key(value, mode, nullptr, &sink.sink) == CN_OK;
    *len = sink.len;
    return ok;
}

CN_TEST(u_val_mode_eq_is_key)
{
    static uint8_t bytes[N_TEXTS][LIT_BYTES];
    static val_ref values[N_TEXTS];
    static uint8_t keys[N_TEXTS][LIT_BYTES];
    static uint32_t key_len[N_TEXTS];
    static bool keyed[N_TEXTS];
    static bool split[N_MODES][N_TAGS][N_TAGS];
    static bool present[N_TAGS];
    for (uint32_t i = 0; i < N_TEXTS; i++) {
        values[i] = value_of(texts[i], bytes[i]);
        present[values[i].tag] = true;
    }
    for (uint8_t mode = VAL_CMP_CYPHER; mode <= VAL_CMP_SPARQL_VALUE; mode++) {
        for (uint32_t i = 0; i < N_TEXTS; i++) keyed[i] = key_of(mode, &values[i], keys[i], &key_len[i]);
        for (uint32_t i = 0; i < N_TEXTS; i++) {
            for (uint32_t j = 0; j < N_TEXTS; j++) {
                int8_t tri = 0;
                bool equal = val_equal(&values[i], &values[j], mode, &ctx, &tri) == CN_OK && tri == 1;
                bool same_key =
                    keyed[i] && keyed[j] && key_len[i] == key_len[j] && memcmp(keys[i], keys[j], key_len[i]) == 0;
                uint8_t left = values[i].tag;
                uint8_t right = values[j].tag;
                if (equal == same_key) continue;
                split[mode][left][right] = true;
                bool claimed = val_mode_eq_is_key(mode, 1u << left, 1u << right);
                if (claimed)
                    printf("  mode %u: %s vs %s: equal %d, same key %d\n", mode, texts[i], texts[j], equal, same_key);
                CN_CHECK(!claimed);
            }
        }
        // Every pair of tags of the corpus that the call refuses has values that tell equality from keys.
        for (uint32_t left = 0; left < N_TAGS; left++) {
            for (uint32_t right = 0; right < N_TAGS; right++) {
                bool refused = present[left] && present[right] && !val_mode_eq_is_key(mode, 1u << left, 1u << right);
                if (refused && !split[mode][left][right]) printf("  mode %u: tags %u, %u refused\n", mode, left, right);
                CN_CHECK(!refused || split[mode][left][right]);
            }
        }
    }
    // Sets of tags: one refused pair refuses the sets, and an empty set has nothing to refuse.
    uint32_t number = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT;
    CN_CHECK(!val_mode_eq_is_key(VAL_CMP_GREMLIN, number, number) &&
             val_mode_eq_is_key(VAL_CMP_CYPHER, number, number));
    CN_CHECK(val_mode_eq_is_key(VAL_CMP_GREMLIN, number, 1u << FMT_TAG_STRING));
    CN_CHECK(val_mode_eq_is_key(VAL_CMP_GREMLIN, 0, number));
}
