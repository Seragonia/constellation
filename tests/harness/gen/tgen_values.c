/* Boundary scalars and the stream of the long decimal literal. */
#include "tgen.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

static const int64_t int64_boundaries[TGEN_INT64_BOUNDARY_COUNT] = {
    INT64_MIN, INT64_MIN + 1, -1, 0, 1, INT64_MAX - 1, INT64_MAX,
};

static const double float64_boundaries[TGEN_FLOAT64_BOUNDARY_COUNT] = {
    -0.0, 0.0, DBL_MIN, 0x1.0p-1074, DBL_MAX, -DBL_MAX, INFINITY, -INFINITY, NAN,
};

enum { ZERO_PIECE_BYTES = 2048 };

cn_status tgen_int64_boundary(uint32_t index, int64_t *value)
{
    if (index >= TGEN_INT64_BOUNDARY_COUNT) return CN_ERR_ARGUMENT;
    *value = int64_boundaries[index];
    return CN_OK;
}

cn_status tgen_float64_boundary(uint32_t index, double *value)
{
    if (index >= TGEN_FLOAT64_BOUNDARY_COUNT) return CN_ERR_ARGUMENT;
    *value = float64_boundaries[index];
    return CN_OK;
}

static cn_status write_text(const tgen_sink *out, const char *text)
{
    return out->write(out->ctx, (const uint8_t *)text, strlen(text));
}

static cn_status write_zeros(const tgen_sink *out, uint64_t count)
{
    uint8_t piece[ZERO_PIECE_BYTES];
    memset(piece, '0', sizeof piece);
    while (count > 0) {
        size_t n = count < sizeof piece ? (size_t)count : sizeof piece;
        CN_TRY(out->write(out->ctx, piece, n));
        count -= n;
    }
    return CN_OK;
}

cn_status tgen_decimal_literal_line(const tgen_sink *out, uint64_t zeros)
{
    CN_TRY(write_text(out, "<urn:tgen:s> <urn:tgen:p> \"0."));
    CN_TRY(write_zeros(out, zeros));
    return write_text(out, "1\"^^<http://www.w3.org/2001/XMLSchema#decimal> .\n");
}
