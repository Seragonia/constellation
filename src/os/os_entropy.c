/* Entropy from the OS generator. */
#include "os_internal.h"

#include <bcrypt.h>

cn_status os_random(void *buf, uint32_t len)
{
    os_count(OS_CALL_OTHER);
    NTSTATUS status = BCryptGenRandom(nullptr, buf, len, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return NT_SUCCESS(status) ? CN_OK : CN_ERR_NO_ENTROPY;
}
