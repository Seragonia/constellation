/* CRC32C: the check value, chaining, and base_crc32c against the table. */
#include "crc32c.h"
#include "cn_test.h"

static const uint8_t check_input[] = "123456789";

CN_TEST(u_base_crc32c)
{
    CN_CHECK(base_crc32c(0, check_input, 9) == 0xE3069283);
    CN_CHECK(base_crc32c_table(0, check_input, 9) == 0xE3069283);
    CN_CHECK(base_crc32c(base_crc32c(0, check_input, 4), check_input + 4, 5) == 0xE3069283);
    CN_CHECK(base_crc32c(0, nullptr, 0) == 0);
    CN_CHECK(base_crc32c(0x12345678, nullptr, 0) == 0x12345678);
    uint8_t zeros[32] = {0};
    // Published iSCSI vector: 32 zero bytes.
    CN_CHECK(base_crc32c(0, zeros, sizeof zeros) == 0x8A9136AA);
}

CN_TEST(u_base_crc32c_hw_table)
{
    uint8_t buffer[300];
    for (uint32_t i = 0; i < sizeof buffer; i++) buffer[i] = (uint8_t)(i * 167 + 13);
    for (uint32_t offset = 0; offset < 8; offset++) {
        for (uint32_t len = 0; len + offset <= sizeof buffer; len++) {
            uint32_t seed = len * 0x9E3779B9u;
            CN_CHECK(base_crc32c(seed, buffer + offset, len) == base_crc32c_table(seed, buffer + offset, len));
        }
    }
}
