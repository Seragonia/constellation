/* x_harness_no_popup: a library whose first C API call traps, as a CN_ASSERT does. */
#include <stdint.h>

#if defined(_WIN32)
#define CN_EXPORT __declspec(dllexport)
#else
#define CN_EXPORT __attribute__((visibility("default")))
#endif

CN_EXPORT uint32_t cn_abi_version(void);

CN_EXPORT uint32_t cn_abi_version(void)
{
    __builtin_trap();
}
