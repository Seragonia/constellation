/* Constellation: Arrow C stream export and import, for trusted callers only. Compiles as C11 and as C++17. */
#ifndef CONSTELLATION_ARROW_H
#define CONSTELLATION_ARROW_H

#include "constellation.h"

#ifdef __cplusplus
extern "C" {
#endif

struct ArrowArrayStream;
typedef struct cn_arrow_allocator {
    void *(*alloc)(void *ctx, uint64_t bytes);          /* consumer's thread, inside get_next */
    void (*free)(void *ctx, void *ptr, uint64_t bytes); /* any thread, from an array's release */
    void *ctx;                                          /* outlives every array the stream exported */
} cn_arrow_allocator;
#define CN_ARROW_ERROR     0u
#define CN_ARROW_REFERENCE 1u
#define CN_ARROW_HOST      2u
typedef struct cn_arrow_options {
    uint32_t struct_size;
    uint32_t large_values;               /* CN_ARROW_*; HOST needs allocator */
    const cn_arrow_allocator *allocator; /* copied at the call */
} cn_arrow_options;
CN_API cn_status cn_result_arrow_stream(cn_result, const cn_arrow_options *, struct ArrowArrayStream *out, cn_error *);
CN_API cn_status cn_bind_arrow_source(cn_stmt, const char *name, uint64_t name_len, struct ArrowArrayStream *stream);

#ifdef __cplusplus
}
#endif

#endif
