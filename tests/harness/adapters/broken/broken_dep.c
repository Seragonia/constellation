/* x_harness_no_popup: a library that imports from broken_missing, which the build deletes after linking, so loading
 * it fails the way a missing sanitizer runtime does. */
#include <stdint.h>

#if defined(_WIN32)
#define CN_EXPORT __declspec(dllexport)
#define CN_IMPORT __declspec(dllimport)
#else
#define CN_EXPORT __attribute__((visibility("default")))
#define CN_IMPORT
#endif

CN_IMPORT uint32_t broken_missing_version(void);
CN_EXPORT uint32_t cn_abi_version(void);

CN_EXPORT uint32_t cn_abi_version(void)
{
    return broken_missing_version();
}
