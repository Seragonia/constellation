/* The dot commands of the interactive input: the word after the dot and the argument. The program runs them. */
#include <string.h>

#include "cli.h"

static bool dot_blank(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

void cli_dot_parse(char *line, struct cli_dot *out)
{
    static const struct {
        const char *name;
        uint32_t kind;
    } names[] = {
        {"help", CLI_DOT_HELP},     {"param", CLI_DOT_PARAM},
        {"params", CLI_DOT_PARAMS}, {"run", CLI_DOT_RUN},
        {"format", CLI_DOT_FORMAT}, {"language", CLI_DOT_LANGUAGE},
        {"timer", CLI_DOT_TIMER},   {"memory", CLI_DOT_MEMORY},
        {"open", CLI_DOT_OPEN},     {"read", CLI_DOT_READ},
        {"quit", CLI_DOT_QUIT},     {"templates", CLI_DOT_TEMPLATES},
        {"schema", CLI_DOT_SCHEMA}, {"grammar", CLI_DOT_GRAMMAR},
        {"output", CLI_DOT_OUTPUT}, {"operation", CLI_DOT_OPERATION},
    };
    char *p = line;
    while (dot_blank(*p)) p++;
    if (*p == '.') p++;
    out->word = p;
    while (*p != '\0' && !dot_blank(*p)) p++;
    if (*p != '\0') {
        *p++ = '\0';
        while (dot_blank(*p)) p++;
    }
    out->arg = p;
    size_t n = strlen(p);
    while (n > 0 && dot_blank(p[n - 1])) p[--n] = '\0';
    out->kind = CLI_DOT_UNKNOWN;
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strcmp(names[i].name, out->word) == 0) out->kind = names[i].kind;
}
