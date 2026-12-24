/* x_harness_no_popup: the dependency of broken_dep, deleted after linking. */
#include <stdint.h>

#if defined(_WIN32)
#define CN_EXPORT __declspec(dllexport)
#else
#define CN_EXPORT __attribute__((visibility("default")))
#endif

CN_EXPORT uint32_t broken_missing_version(void);

CN_EXPORT uint32_t broken_missing_version(void)
{
    return 1;
}
