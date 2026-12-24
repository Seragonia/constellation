/* GraphQL front end: executable documents over the stored schema, and SDL documents as schema writes. */
#ifndef CN_LANG_GRAPHQL_H
#define CN_LANG_GRAPHQL_H
#include "lang.h"
#include "val.h"
extern const struct lang_frontend lang_graphql_frontend; /* lang CN_LANG_GRAPHQL, name "graphql" */
/* KS_CATALOG descriptor of the stored schema: the SDL as a value (inline or large). Both directions use one
 * validator. */
[[nodiscard]] cn_status lang_graphql_schema_encode(const struct base_src *sdl, struct val_sink *out);
[[nodiscard]] bool lang_graphql_schema_decode(base_cursor *input, val_ref *sdl);
#endif
