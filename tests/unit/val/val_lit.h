/* Test values from text: Cypher-like literals encoded as fmt values, a sink into a buffer, and key and compare helpers.
 *
 * null true false 12 -3 1.5 -0.0 NaN Inf -Inf d1.50 (decimal) 'text' ('\0' is a zero byte) [items] {key: value}
 * N(graph,id) R(graph,src,type,dst,rank) P(N(..) R(..) N(..) ..) with <R(..) for a step against the relationship
 * date(days) lt(nanos) t(nanos,offset) ldt(seconds,nanos) dt(seconds,nanos,offset[,zone])
 * dur(months,days,seconds,nanos) U(high,low) (UUID) b'bytes' i'iri' bn(id) L('lexical',datatype,'language',direction)
 * unbound
 */
#ifndef VAL_LIT_H
#define VAL_LIT_H

#include "val.h"

enum { LIT_BYTES = 8192 };

struct test_sink {
    struct val_sink sink;
    uint8_t *bytes;
    uint32_t cap;
    uint32_t len;
};

struct test_sink test_sink_of(uint8_t *bytes, uint32_t cap);

/* Encodes text. False on text that it cannot read. */
bool lit_encode(const char *text, uint8_t *out, uint32_t cap, uint32_t *len);

/* Encodes and decodes text into one of a ring of buffers. Traps when either fails. */
val_ref lit(const char *text);

/* Writes the Cypher key of value into key and returns its length. Traps on failure. */
uint32_t lit_key(const val_ref *value, uint8_t *key, uint32_t cap);
uint32_t lit_key_in(uint8_t mode, const val_ref *value, uint8_t *key, uint32_t cap);

int lit_bytes_order(const uint8_t *left, uint32_t left_len, const uint8_t *right, uint32_t right_len);

#endif
