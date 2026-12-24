/* SipHash against the reference vectors: key 00..0f, message 00..len-1. */
#include "cn_test.h"

#include "base.h"

static const uint32_t vector_lens[6] = {0, 1, 7, 8, 15, 63};

static uint8_t key[16];
static uint8_t message[64];

static void fill_inputs(void)
{
    for (uint32_t i = 0; i < 16; i++) key[i] = (uint8_t)i;
    for (uint32_t i = 0; i < 64; i++) message[i] = (uint8_t)i;
}

static uint64_t hash_whole(uint32_t c_rounds, uint32_t d_rounds, bool wide, uint32_t len, uint64_t *high)
{
    base_siphash state;
    base_siphash_init(&state, key, c_rounds, d_rounds, wide);
    base_siphash_update(&state, message, len);
    return base_siphash_final(&state, high);
}

CN_TEST(u_base_siphash_24)
{
    // Reference outputs as little-endian integers. The one for length 15 is the paper's a129ca6149be45e5.
    static const uint64_t expected[6] = {0x726fdb47dd0e0e31, 0x74f839c593dc67fd, 0xab0200f58b01d137,
                                         0x93f5f5799a932462, 0xa129ca6149be45e5, 0x958a324ceb064572};
    fill_inputs();
    for (uint32_t i = 0; i < 6; i++) CN_CHECK(hash_whole(2, 4, false, vector_lens[i], nullptr) == expected[i]);
}

CN_TEST(u_base_siphash_24_128)
{
    static const uint64_t expected[6][2] = {
        {0xe6a825ba047f81a3, 0x930255c71472f66d}, {0x44af996bd8c187da, 0x45fc229b11597634},
        {0x53c1dbd8beebf1a1, 0x3982f01fa64ab8c0}, {0x61f55862baa9623b, 0xb49714f364e2830f},
        {0x11a8b03399e99354, 0xd9c3cf970fec087e}, {0x4a83502f77d15051, 0x7cbd3f979a063e50},
    };
    fill_inputs();
    for (uint32_t i = 0; i < 6; i++) {
        uint64_t high = 0;
        CN_CHECK(hash_whole(2, 4, true, vector_lens[i], &high) == expected[i][0]);
        CN_CHECK(high == expected[i][1]);
    }
}

CN_TEST(u_base_siphash_13)
{
    static const uint64_t expected[6] = {0xabac0158050fc4dc, 0xc9f49bf37d57ca93, 0xd3927d989bb11140,
                                         0x369095118d299a8e, 0xd320d86d2a519956, 0x9d199062b7bbb3a8};
    fill_inputs();
    for (uint32_t i = 0; i < 6; i++) CN_CHECK(hash_whole(1, 3, false, vector_lens[i], nullptr) == expected[i]);
}

CN_TEST(u_base_siphash_pieces)
{
    fill_inputs();
    for (uint32_t split = 0; split <= 63; split++) {
        for (uint32_t second = split; second <= 63; second++) {
            base_siphash state;
            base_siphash_init(&state, key, 2, 4, true);
            base_siphash_update(&state, message, split);
            base_siphash_update(&state, message + split, second - split);
            base_siphash_update(&state, message + second, 63 - second);
            uint64_t high = 0;
            uint64_t whole_high = 0;
            CN_CHECK(base_siphash_final(&state, &high) == hash_whole(2, 4, true, 63, &whole_high));
            CN_CHECK(high == whole_high);
        }
    }
}
