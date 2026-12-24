/* Command line: writes one generated data set to a file. */
#include "tgen.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum kind {
    KIND_UNIFORM_EDGES,
    KIND_POWERLAW_EDGES,
    KIND_INT64_BOUNDARIES,
    KIND_FLOAT64_BOUNDARIES,
    KIND_DECIMAL_LITERAL,
    KIND_UNKNOWN,
};

struct options {
    enum kind kind;
    const char *out;
    uint64_t seed;
    uint64_t nodes;
    uint64_t edges;
    uint64_t zeros;
};

static const char usage_text[] =
    "usage: tgen <uniform-edges|powerlaw-edges|int64-boundaries|float64-boundaries|decimal-literal>\n"
    "            --out FILE [--seed N] [--nodes N] [--edges N] [--zeros N]\n";

static enum kind parse_kind(const char *name)
{
    static const struct {
        const char *name;
        enum kind kind;
    } kinds[] = {
        {"uniform-edges", KIND_UNIFORM_EDGES},       {"powerlaw-edges", KIND_POWERLAW_EDGES},
        {"int64-boundaries", KIND_INT64_BOUNDARIES}, {"float64-boundaries", KIND_FLOAT64_BOUNDARIES},
        {"decimal-literal", KIND_DECIMAL_LITERAL},
    };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        if (strcmp(name, kinds[i].name) == 0) return kinds[i].kind;
    }
    return KIND_UNKNOWN;
}

static bool parse_u64(const char *text, uint64_t *out)
{
    if (text[0] == '-' || text[0] == '\0') return false;
    errno = 0;
    char *end;
    unsigned long long value = strtoull(text, &end, 10);
    if (errno != 0 || *end != '\0') return false;
    *out = (uint64_t)value;
    return true;
}

static bool parse_args(int argc, char **argv, struct options *opt)
{
    if (argc < 2) return false;
    opt->kind = parse_kind(argv[1]);
    if (opt->kind == KIND_UNKNOWN) return false;
    opt->out = nullptr;
    opt->seed = 1;
    opt->nodes = 0;
    opt->edges = 0;
    opt->zeros = 0;
    for (int i = 2; i < argc; i += 2) {
        if (i + 1 >= argc) return false;
        const char *flag = argv[i];
        const char *value = argv[i + 1];
        if (strcmp(flag, "--out") == 0) {
            opt->out = value;
            continue;
        }
        uint64_t *target;
        if (strcmp(flag, "--seed") == 0) {
            target = &opt->seed;
        } else if (strcmp(flag, "--nodes") == 0) {
            target = &opt->nodes;
        } else if (strcmp(flag, "--edges") == 0) {
            target = &opt->edges;
        } else if (strcmp(flag, "--zeros") == 0) {
            target = &opt->zeros;
        } else {
            return false;
        }
        if (!parse_u64(value, target)) return false;
    }
    return opt->out != nullptr;
}

static cn_status file_write(void *ctx, const uint8_t *bytes, size_t n)
{
    return fwrite(bytes, 1, n, ctx) == n ? CN_OK : CN_ERR_IO;
}

static cn_status write_edges(const tgen_sink *out, const struct options *opt, enum tgen_shape shape)
{
    tgen_edges gen;
    CN_TRY(tgen_edges_init(&gen, shape, opt->seed, opt->nodes, opt->edges));
    char line[64];
    for (;;) {
        uint64_t src;
        uint64_t dst;
        cn_status status = tgen_edges_next(&gen, &src, &dst);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        int length = snprintf(line, sizeof line, "%" PRIu64 ",%" PRIu64 "\n", src, dst);
        if (length < 0) return CN_ERR_IO;
        CN_TRY(out->write(out->ctx, (const uint8_t *)line, (size_t)length));
    }
}

static cn_status write_int64_boundaries(const tgen_sink *out)
{
    char line[32];
    for (uint32_t i = 0; i < TGEN_INT64_BOUNDARY_COUNT; i++) {
        int64_t value;
        CN_TRY(tgen_int64_boundary(i, &value));
        int length = snprintf(line, sizeof line, "%" PRId64 "\n", value);
        if (length < 0) return CN_ERR_IO;
        CN_TRY(out->write(out->ctx, (const uint8_t *)line, (size_t)length));
    }
    return CN_OK;
}

static cn_status write_float64_boundaries(const tgen_sink *out)
{
    char line[64];
    for (uint32_t i = 0; i < TGEN_FLOAT64_BOUNDARY_COUNT; i++) {
        double value;
        CN_TRY(tgen_float64_boundary(i, &value));
        // The sign bit of NaN differs between C libraries, but the text form must not.
        int length =
            isnan(value) ? snprintf(line, sizeof line, "nan\n") : snprintf(line, sizeof line, "%.17g\n", value);
        if (length < 0) return CN_ERR_IO;
        CN_TRY(out->write(out->ctx, (const uint8_t *)line, (size_t)length));
    }
    return CN_OK;
}

static cn_status write_kind(const tgen_sink *out, const struct options *opt)
{
    switch (opt->kind) {
    case KIND_UNIFORM_EDGES: return write_edges(out, opt, TGEN_UNIFORM);
    case KIND_POWERLAW_EDGES: return write_edges(out, opt, TGEN_POWERLAW);
    case KIND_INT64_BOUNDARIES: return write_int64_boundaries(out);
    case KIND_FLOAT64_BOUNDARIES: return write_float64_boundaries(out);
    case KIND_DECIMAL_LITERAL: return tgen_decimal_literal_line(out, opt->zeros);
    case KIND_UNKNOWN: break;
    }
    return CN_ERR_ARGUMENT;
}

int main(int argc, char **argv)
{
    struct options opt;
    if (!parse_args(argc, argv, &opt)) {
        fputs(usage_text, stderr);
        return 2;
    }
    FILE *file = fopen(opt.out, "wb");
    if (file == nullptr) {
        fprintf(stderr, "tgen: cannot open %s\n", opt.out);
        return 1;
    }
    tgen_sink sink = {.write = file_write, .ctx = file};
    cn_status status = write_kind(&sink, &opt);
    if (fclose(file) != 0 && status == CN_OK) status = CN_ERR_IO;
    if (status != CN_OK) {
        fprintf(stderr, "tgen: failed with status %u\n", status);
        return 1;
    }
    return 0;
}
