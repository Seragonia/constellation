/* Entropy from the OS generator. */
#include "os_internal.h"

#include <sys/random.h>

enum { OS_ENTROPY_PIECE = 256 }; /* the most getentropy gives per call */

cn_status os_random(void *buf, uint32_t len)
{
    uint8_t *at = buf;
    while (len > 0) {
        uint32_t piece = len < OS_ENTROPY_PIECE ? len : OS_ENTROPY_PIECE;
        os_count(OS_CALL_OTHER);
#ifdef __APPLE__
        if (getentropy(at, piece) != 0) return CN_ERR_NO_ENTROPY;
#else
        ssize_t got = getrandom(at, piece, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return CN_ERR_NO_ENTROPY;
        piece = (uint32_t)got;
#endif
        at += piece;
        len -= piece;
    }
    return CN_OK;
}
