/* BM25 term weights, computed in one fixed order of binary64 steps with the correctly rounded logarithm. */
#include "fts_internal.h"

#include "cr_log.h"

static constexpr double BM25_K1 = 1.2;
static constexpr double BM25_B = 0.75;

double fts_bm25_idf(uint64_t n_docs, uint64_t doc_freq)
{
    double n = (double)n_docs, frequency = (double)doc_freq;
    return cr_log(1.0 + (n - frequency + 0.5) / (frequency + 0.5));
}

double fts_bm25(uint64_t n_docs, uint64_t total_tokens, double idf, uint64_t term_freq, uint64_t doc_tokens)
{
    double average = (double)total_tokens / (double)n_docs;
    double norm = BM25_K1 * ((1.0 - BM25_B) + BM25_B * ((double)doc_tokens / average));
    double term = (double)term_freq;
    return idf * ((term * (BM25_K1 + 1.0)) / (term + norm));
}
