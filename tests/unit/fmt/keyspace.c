/* The keyspace registry against the rules of the keyspace table. */
#include "cn_test.h"
#include "fmt.h"

CN_TEST(u_fmt_keyspace)
{
    uint32_t rows = 0;
    for (uint32_t tag = 0; tag <= UINT16_MAX; tag++) {
        const struct fmt_keyspace_info *info = fmt_keyspace((uint16_t)tag);
        if (info == nullptr) continue;
        rows++;
        uint32_t family = tag >> 8;
        bool dict = tag == FMT_KS_TERM2ID || tag == FMT_KS_ID2TERM || tag == FMT_KS_NAMES || tag == FMT_KS_NAMEID ||
                    tag == FMT_KS_FT_TERM;
        bool packed = info->leaf_kind == FMT_PAGE_LEAF_PACKED;
        CN_CHECK(info->tag == tag);
        CN_CHECK((info->ks_class == FMT_KS_CLASS_M) == (tag >= 0x8000));
        CN_CHECK((info->ks_class == FMT_KS_CLASS_DICT) == dict);
        CN_CHECK(info->per_index == (tag == FMT_KS_KEY || tag == FMT_KS_FKEY || family == 0x04));
        CN_CHECK(info->merge_sum == (tag == FMT_KS_STATDELTA || tag == FMT_KS_FT_STAT));
        CN_CHECK(packed || info->leaf_kind == FMT_PAGE_LEAF_SLOTTED);
        CN_CHECK(packed == (info->arity != 0) && info->key_cols <= info->arity && (packed || !info->has_value));
        CN_CHECK(info->key_cols == info->arity || tag == FMT_KS_NODE || tag == FMT_KS_OUT);
        CN_CHECK(info->guard_col <= info->key_cols &&
                 (info->summary == FMT_KS_SUMMARY_SIGNATURE) == (info->summary_col != 0));
        CN_CHECK(info->summary_col <= info->key_cols);
    }
    CN_CHECK(rows == 41 && fmt_keyspace(0) == nullptr && fmt_keyspace(0x8008) == nullptr);
    // Endpoint guards, value summaries and signatures, as the table lists them.
    CN_CHECK(fmt_keyspace(FMT_KS_NODE)->guard_col == 1 && fmt_keyspace(FMT_KS_OUT)->guard_col == 1 &&
             fmt_keyspace(FMT_KS_IN)->guard_col == 1 && fmt_keyspace(FMT_KS_LABEL)->guard_col == 2 &&
             fmt_keyspace(FMT_KS_RTYPE)->guard_col == 2 && fmt_keyspace(FMT_KS_SPOG)->guard_col == 0);
    CN_CHECK(fmt_keyspace(FMT_KS_NPROP)->summary == FMT_KS_SUMMARY_VALUE &&
             fmt_keyspace(FMT_KS_EPROP)->summary == FMT_KS_SUMMARY_NONE);
    CN_CHECK(fmt_keyspace(FMT_KS_SPOG)->summary_col == 1 && fmt_keyspace(FMT_KS_OSPG)->summary_col == 2 &&
             fmt_keyspace(FMT_KS_POSG)->summary == FMT_KS_SUMMARY_NONE);
    CN_CHECK(fmt_keyspace(FMT_KS_NODE)->arity == 3 && fmt_keyspace(FMT_KS_OUT)->arity == 5 &&
             fmt_keyspace(FMT_KS_IN)->arity == 4 && fmt_keyspace(FMT_KS_RTYPE)->key_cols == 3 &&
             fmt_keyspace(FMT_KS_ID2TERM)->has_value && fmt_keyspace(FMT_KS_FT_DOC)->arity == 1);
}
