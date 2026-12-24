/* Another JNI library, loaded beside the binding. It exports the engine's own entry-point names, to which the binding
 * must never resolve (u_java_other_native). */
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>

/* The Arrow C stream interface. */
struct ArrowArray {
    int64_t length, null_count, offset, n_buffers, n_children;
    const void **buffers;
    struct ArrowArray **children;
    struct ArrowArray *dictionary;
    void (*release)(struct ArrowArray *);
    void *private_data;
};
struct ArrowArrayStream {
    int (*get_schema)(struct ArrowArrayStream *, void *);
    int (*get_next)(struct ArrowArrayStream *, struct ArrowArray *);
    const char *(*get_last_error)(struct ArrowArrayStream *);
    void (*release)(struct ArrowArrayStream *);
    void *private_data;
};

JNIEXPORT jlong JNICALL Java_EngineTest_streamNew(JNIEnv *env, jclass c);
JNIEXPORT jlong JNICALL Java_EngineTest_streamSum(JNIEnv *env, jclass c, jlong address);

JNIEXPORT jlong JNICALL Java_EngineTest_streamNew(JNIEnv *env, jclass c)
{
    (void)env;
    (void)c;
    return (jlong)(intptr_t)calloc(1, sizeof(struct ArrowArrayStream));
}

/* Reads the stream to its end, releases and frees it: the sum of its first column, an int64, or -1. */
JNIEXPORT jlong JNICALL Java_EngineTest_streamSum(JNIEnv *env, jclass c, jlong address)
{
    (void)env;
    (void)c;
    struct ArrowArrayStream *stream = (struct ArrowArrayStream *)(intptr_t)address;
    int64_t sum = stream->release == nullptr ? -1 : 0;
    while (sum >= 0) {
        struct ArrowArray array = {0};
        if (stream->get_next(stream, &array) != 0) sum = -1;
        if (sum < 0 || array.release == nullptr) break;
        const struct ArrowArray *column = array.children[0];
        const int64_t *data = (const int64_t *)column->buffers[1] + column->offset;
        for (int64_t i = 0; i < column->length; i++) sum += data[i];
        array.release(&array);
    }
    if (stream->release != nullptr) stream->release(stream);
    free(stream);
    return sum;
}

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
