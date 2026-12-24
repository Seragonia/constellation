/* Cut long key components, and the keyed hash behind them. */
#include "cn_test.h"
#include "fmt.h"

static const uint8_t db_key[16] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};

static void hash_whole(cn_slice bytes, uint8_t out[FMT_KEY_HASH_BYTES])
{
    struct fmt_hash_state state = {0};
    fmt_key_hash(db_key, &state, bytes, true, out);
}

CN_TEST(u_fmt_key_hash)
{
    static uint8_t component[3000];
    for (uint32_t i = 0; i < sizeof component; i++) component[i] = (uint8_t)(i * 7 + 1);
    uint8_t whole[FMT_KEY_HASH_BYTES];
    hash_whole((cn_slice){component, sizeof component}, whole);

    // Any split into pieces gives the same hash, which is the SipHash-2-4-128 of the whole component.
    static const uint32_t pieces[] = {1, 7, 8, 400, 2999};
    for (uint32_t i = 0; i < sizeof pieces / sizeof pieces[0]; i++) {
        struct fmt_hash_state state = {0};
        uint8_t streamed[FMT_KEY_HASH_BYTES] = {0};
        for (uint32_t done = 0; done < sizeof component; done += pieces[i]) {
            uint32_t take = sizeof component - done < pieces[i] ? (uint32_t)sizeof component - done : pieces[i];
            fmt_key_hash(db_key, &state, (cn_slice){component + done, take}, done + take == sizeof component, streamed);
        }
        CN_CHECK(memcmp(whole, streamed, sizeof whole) == 0);
    }
    base_siphash sip;
    base_siphash_init(&sip, db_key, 2, 4, true);
    base_siphash_update(&sip, component, sizeof component);
    uint64_t high = 0;
    uint64_t low = base_siphash_final(&sip, &high);
    base_cursor read = {whole, whole + sizeof whole};
    uint64_t read_low = 0;
    uint64_t read_high = 0;
    CN_CHECK(base_rd_u64le(&read, &read_low) && base_rd_u64le(&read, &read_high) && read_low == low &&
             read_high == high);

    // One state hashes component after component: the last piece of one component leaves the state ready for the next.
    struct fmt_hash_state reused = {0};
    uint8_t second[FMT_KEY_HASH_BYTES];
    fmt_key_hash(db_key, &reused, (cn_slice){component, 10}, true, second);
    fmt_key_hash(db_key, &reused, (cn_slice){component, sizeof component}, true, second);
    CN_CHECK(memcmp(whole, second, sizeof whole) == 0);

    uint8_t other[FMT_KEY_HASH_BYTES];
    component[2999] ^= 1;
    hash_whole((cn_slice){component, sizeof component}, other);
    CN_CHECK(memcmp(whole, other, sizeof whole) != 0);
}

static void constant_hash(const uint8_t key16[16], struct fmt_hash_state *state, cn_slice bytes, bool last,
                          uint8_t out[16])
{
    (void)key16;
    (void)bytes;
    state->started = true;
    if (last) memset(out, 0x42, FMT_KEY_HASH_BYTES);
}

enum { LONG_VALUE = 1000, KEY_BYTES = 600 };

/* keyspace BE, a long string component cut at 400 bytes, then either the owner id BE or the disambiguator. */
static uint32_t cut_key(uint16_t keyspace, const uint8_t *value, bool dictionary, uint64_t owner, uint32_t disamb,
                        uint8_t *key)
{
    uint8_t hash[FMT_KEY_HASH_BYTES];
    struct fmt_hash_state state = {0};
    fmt_key_hash(db_key, &state, (cn_slice){value, LONG_VALUE}, true, hash);
    key[0] = (uint8_t)(keyspace >> 8);
    key[1] = (uint8_t)keyspace;
    uint32_t len = 0;
    cn_status status =
        fmt_key_cut((cn_slice){value, FMT_KEY_CUT_PREFIX}, hash, dictionary, disamb, key + 2, KEY_BYTES - 2, &len);
    CN_ASSERT(status == CN_OK);
    len += 2;
    if (!dictionary) {
        base_wcursor out = {key + len, key + KEY_BYTES};
        CN_ASSERT(base_wr_u64be(&out, owner));
        len += 8;
    }
    return len;
}

CN_TEST(u_fmt_key_cut_collision)
{
    static const struct {
        uint16_t keyspace;
        bool dictionary;
    } keyspaces[] = {{FMT_KS_KEY, false},    {FMT_KS_FKEY, false},   {FMT_KS_USERID, true},
                     {FMT_KS_TERM2ID, true}, {FMT_KS_FT_TERM, true}, {FMT_KS_NAMES, true}};
    static uint8_t first_value[LONG_VALUE];
    static uint8_t second_value[LONG_VALUE];
    memset(first_value, 'a', sizeof first_value);
    memset(second_value, 'a', sizeof second_value);
    second_value[LONG_VALUE - 1] = 'b';
    void (*saved)(const uint8_t key16[16], struct fmt_hash_state *state, cn_slice bytes, bool last, uint8_t out[16]) =
        fmt_key_hash;
    fmt_key_hash = constant_hash;
    uint8_t first[KEY_BYTES];
    uint8_t second[KEY_BYTES];
    bool all_ok = true;
    for (uint32_t i = 0; i < sizeof keyspaces / sizeof keyspaces[0]; i++) {
        bool dictionary = keyspaces[i].dictionary;
        uint32_t first_len = cut_key(keyspaces[i].keyspace, first_value, dictionary, 10, 0, first);
        uint32_t second_len = cut_key(keyspaces[i].keyspace, second_value, dictionary, 11, 1, second);
        uint32_t cut_len = 2 + FMT_KEY_CUT_PREFIX + 2 + FMT_KEY_HASH_BYTES;
        // The two values collide on every cut byte and coexist through the owner or the disambiguator.
        all_ok = all_ok && first_len == second_len && first_len <= FMT_KEY_MAX && memcmp(first, second, cut_len) == 0 &&
                 memcmp(first, second, first_len) < 0 && first[2 + FMT_KEY_CUT_PREFIX] == 0xFF &&
                 first_len == cut_len + (dictionary ? FMT_KEY_DISAMB_BYTES : 8);
    }
    fmt_key_hash = saved;
    CN_CHECK(all_ok);

    // A cut component sorts after every uncut key that has the same first 400 bytes.
    uint8_t uncut[KEY_BYTES];
    memcpy(uncut, first, 2 + FMT_KEY_CUT_PREFIX);
    uncut[2 + FMT_KEY_CUT_PREFIX] = 0xFE;
    CN_CHECK(memcmp(uncut, first, 2 + FMT_KEY_CUT_PREFIX + 1) < 0);

    uint32_t len = 1;
    uint8_t hash[FMT_KEY_HASH_BYTES] = {0};
    CN_CHECK(fmt_key_cut((cn_slice){first_value, FMT_KEY_CUT_PREFIX - 1}, hash, false, 0, first, KEY_BYTES, &len) ==
             CN_ERR_INTERNAL);
    CN_CHECK(len == 0);
    CN_CHECK(fmt_key_cut((cn_slice){first_value, FMT_KEY_CUT_PREFIX}, hash, true, 0, first, 421, &len) ==
             CN_ERR_INTERNAL);
    CN_CHECK(fmt_key_cut((cn_slice){first_value, FMT_KEY_CUT_PREFIX}, hash, true, 0x01020304, first, 422, &len) ==
             CN_OK);
    CN_CHECK(len == 422 && first[400] == 0xFF && first[401] == 0xFF && first[418] == 1 && first[421] == 4);
}
