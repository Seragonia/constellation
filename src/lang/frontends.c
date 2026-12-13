/* The built front ends; src/lang/CMakeLists.txt defines CN_FRONTEND_<NAME> for each one that defines its object. */
#include "lang.h"

#ifdef CN_FRONTEND_OPENCYPHER
#include "opencypher.h"
#endif
#ifdef CN_FRONTEND_GREMLIN
#include "gremlin.h"
#endif
#ifdef CN_FRONTEND_SPARQL
#include "sparql.h"
#endif
#ifdef CN_FRONTEND_GRAPHQL
#include "graphql.h"
#endif
#ifdef CN_FRONTEND_GQL
#include "gql.h"
#endif

static const struct lang_frontend *const frontends[] = {
#ifdef CN_FRONTEND_OPENCYPHER
    &lang_opencypher_frontend,
#endif
#ifdef CN_FRONTEND_GREMLIN
    &lang_gremlin_frontend,
#endif
#ifdef CN_FRONTEND_SPARQL
    &lang_sparql_frontend,
#endif
#ifdef CN_FRONTEND_GRAPHQL
    &lang_graphql_frontend,
#endif
#ifdef CN_FRONTEND_GQL
    &lang_gql_frontend,
#endif
    nullptr,
};

const struct lang_frontend *lang_frontend_find(cn_lang lang)
{
    for (const struct lang_frontend *const *f = frontends; *f != nullptr; f++) {
        if ((*f)->lang == lang) {
            return *f;
        }
    }
    return nullptr;
}
