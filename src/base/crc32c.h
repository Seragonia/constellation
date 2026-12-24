/* The table CRC32C: the fallback of base_crc32c, and the oracle its tests compare the instruction with. */
#ifndef CN_BASE_CRC32C_H
#define CN_BASE_CRC32C_H

#include "base.h"

uint32_t base_crc32c_table(uint32_t crc, const uint8_t *bytes, size_t n);

#endif
