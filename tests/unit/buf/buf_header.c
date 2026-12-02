/* buf.h: modes and pin limits. */
#include "buf.h"
#include "cn_test.h"

CN_TEST(u_buf_header)
{
    CN_CHECK(BUF_PIN < BUF_SHARED && BUF_SHARED < BUF_EXCLUSIVE);
    CN_CHECK(BUF_PIN_MAX == 12);
}
