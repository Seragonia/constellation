/* base_src over contiguous bytes. */
#include "cn_test.h"

#include "base.h"

CN_TEST(u_base_src_slice)
{
    static const uint8_t text[] = "constellation";
    cn_slice bytes = {text, 13};
    struct base_src src = base_src_slice(&bytes);
    CN_CHECK(src.len == 13);
    uint8_t piece[5];
    uint32_t n = 99;
    CN_CHECK(src.read_at(src.ctx, 0, piece, 5, &n) == CN_OK && n == 5 && memcmp(piece, "const", 5) == 0);
    CN_CHECK(src.read_at(src.ctx, 10, piece, 5, &n) == CN_OK && n == 3 && memcmp(piece, "ion", 3) == 0);
    CN_CHECK(src.read_at(src.ctx, 13, piece, 5, &n) == CN_OK && n == 0);
    cn_slice empty = {nullptr, 0};
    struct base_src none = base_src_slice(&empty);
    CN_CHECK(none.read_at(none.ctx, 0, piece, 5, &n) == CN_OK && n == 0);
}
