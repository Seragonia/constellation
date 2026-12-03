/* Compiled once as C11 -pedantic and once as C++17: the public headers must build as both. */
#include "constellation.h"
#include "constellation_arrow.h"

#ifdef __cplusplus
static_assert(sizeof(cn_value) == 48, "cn_value");
static_assert(sizeof(cn_event) == 64, "cn_event");
static_assert(sizeof(cn_error) == 792 && alignof(cn_error) == 8, "cn_error");
#else
_Static_assert(sizeof(cn_value) == 48, "cn_value");
_Static_assert(sizeof(cn_event) == 64, "cn_event");
_Static_assert(sizeof(cn_error) == 792 && _Alignof(cn_error) == 8, "cn_error");
#endif
