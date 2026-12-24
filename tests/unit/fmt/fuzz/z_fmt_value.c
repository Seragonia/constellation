/* libFuzzer: value heads, large-value and tree references, keyspace rows and cells. What decodes encodes back to the
 * bytes it was read from. */
#include "fmt.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* Decodes one value of type from the input and requires the encoder to write the bytes that were read. */
#define ROUND_TRIP(codec, type)                                                                                        \
    do {                                                                                                               \
        type value;                                                                                                    \
        base_cursor input = {data, data + size};                                                                       \
        base_wcursor out = {bytes, bytes + sizeof bytes};                                                              \
        if (fmt_##codec##_decode(&input, &value))                                                                      \
            CN_ASSERT(fmt_##codec##_encode(&value, &out) && out.p - bytes == input.p - data &&                         \
                      memcmp(bytes, data, (size_t)(input.p - data)) == 0);                                             \
    } while (0)

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static uint8_t bytes[1 << 16];
    ROUND_TRIP(value_head, struct fmt_value_head);
    ROUND_TRIP(pref, fmt_pref);
    ROUND_TRIP(lob, struct fmt_lob);
    ROUND_TRIP(tree_ref, struct fmt_tree_ref);
    ROUND_TRIP(node_row, struct fmt_node_row);
    ROUND_TRIP(graphs_row, struct fmt_graphs_row);
    ROUND_TRIP(status_row, struct fmt_status_row);
    ROUND_TRIP(freed_row, struct fmt_freed_row);
    ROUND_TRIP(drain_row, struct fmt_drain_row);
    ROUND_TRIP(vec_owner_row, struct fmt_vec_owner_row);
    ROUND_TRIP(posting_head, struct fmt_posting_head);
    ROUND_TRIP(ft_doc_tail, struct fmt_ft_doc_tail);
    ROUND_TRIP(vec_cent_tail, struct fmt_vec_cent_tail);
    ROUND_TRIP(sm_leaf_hdr, struct fmt_sm_leaf_hdr);
    ROUND_TRIP(sm_index_entry, struct fmt_sm_index_entry);
    ROUND_TRIP(inner_cell, struct fmt_inner_cell);
    ROUND_TRIP(leaf_cell, struct fmt_leaf_cell);
    return 0;
}
