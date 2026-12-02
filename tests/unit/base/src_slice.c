/* base_src over contiguous bytes. */
#include "cn_test.h"

#include "base.h"

static const uint8_t text[] = "constellation";

/* A source over a descriptor that dies when this function returns. */
[[gnu::noinline]] static struct base_src short_lived(void)
{
    cn_slice bytes = {text, 13};
    return base_src_slice(&bytes);
}

/* Writes over the stack where short_lived's descriptor was. */
[[gnu::noinline]] static void reuse_stack(void)
{
    volatile uint8_t junk[256];
    for (uint32_t i = 0; i < sizeof(junk); i++) junk[i] = 0xA5;
}

CN_TEST(u_base_src_slice)
{
    struct base_src src = short_lived();
    reuse_stack();
    CN_CHECK(src.len == 13);
    uint8_t piece[5];
    uint32_t n = 99;
    CN_CHECK(src.read_at(&src, 0, piece, 5, &n) == CN_OK && n == 5 && memcmp(piece, "const", 5) == 0);
    CN_CHECK(src.read_at(&src, 10, piece, 5, &n) == CN_OK && n == 3 && memcmp(piece, "ion", 3) == 0);
    CN_CHECK(src.read_at(&src, 13, piece, 5, &n) == CN_OK && n == 0);
    cn_slice empty = {nullptr, 0};
    struct base_src none = base_src_slice(&empty);
    CN_CHECK(none.read_at(&none, 0, piece, 5, &n) == CN_OK && n == 0);
}
