/* BM25 term weights in one fixed order of binary64 steps, with the correctly rounded logarithm. */
#include "fts_internal.h"

#include "cr_log.h"

static constexpr double bm25_k1 = 1.2;
static constexpr double bm25_b = 0.75;

double fts_bm25(uint64_t n_docs, uint64_t total_tokens, uint64_t doc_freq, uint64_t term_freq, uint64_t doc_tokens)
{
    double n = (double)n_docs, frequency = (double)doc_freq;
    double idf = cr_log(1.0 + (n - frequency + 0.5) / (frequency + 0.5));
    double average = (double)total_tokens / n;
    double norm = bm25_k1 * ((1.0 - bm25_b) + bm25_b * ((double)doc_tokens / average));
    double term = (double)term_freq;
    return idf * ((term * (bm25_k1 + 1.0)) / (term + norm));
}
