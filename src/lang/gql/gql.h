/* The GQL front end (ISO/IEC 39075): the program's session, transaction and catalog commands are handled here, and its
 * queries and data statements go through the openCypher parser and binder in their GQL mode. */
#ifndef CN_LANG_GQL_H
#define CN_LANG_GQL_H
#include "lang.h"
extern const struct lang_frontend lang_gql_frontend; /* lang CN_LANG_GQL, name "gql" */
#endif
