/* Another JNI library loaded beside the binding: it exports the engine's own entry-point names, which the binding
 * must never resolve to (u_java_other_native). */
#include <jni.h>
#include <stdint.h>

JNIEXPORT uint32_t cn_abi_version(void);
JNIEXPORT const char *cn_version_string(void);

JNIEXPORT uint32_t cn_abi_version(void)
{
    return 0xdead;
}
JNIEXPORT const char *cn_version_string(void)
{
    return "other native";
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
    (void)vm;
    (void)reserved;
    return JNI_VERSION_1_8;
}
