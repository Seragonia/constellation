/* The keyspace registry as data, so the store, bt and the packed codec read one table. */
#include "fmt.h"

enum : uint8_t { D = FMT_KS_CLASS_D, DICT = FMT_KS_CLASS_DICT, M = FMT_KS_CLASS_M };
enum : uint8_t { SL = FMT_PAGE_LEAF_SLOTTED, PK = FMT_PAGE_LEAF_PACKED };
enum : uint8_t { NONE = FMT_KS_SUMMARY_NONE, VALUE = FMT_KS_SUMMARY_VALUE, SIG = FMT_KS_SUMMARY_SIGNATURE };

/* tag, class, MERGE_SUM values, one tree per index, leaf, arity, key_cols, value vector, summaries, summarized
 * column, guard column. */
static const struct fmt_keyspace_info registry[] = {
    {FMT_KS_NODE, D, false, false, PK, 3, 1, false, NONE, 0, 1},
    {FMT_KS_NPROP, D, false, false, PK, 2, 2, true, VALUE, 0, 0},
    {FMT_KS_OUT, D, false, false, PK, 5, 4, false, NONE, 0, 1},
    {FMT_KS_IN, D, false, false, PK, 4, 4, false, NONE, 0, 1},
    {FMT_KS_EPROP, D, false, false, PK, 2, 2, true, NONE, 0, 0},
    {FMT_KS_KEY, D, false, true, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_PMETA, D, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_USERID, D, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_FKEY, D, false, true, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_LABEL, D, false, false, PK, 2, 2, false, NONE, 0, 2},
    {FMT_KS_RTYPE, D, false, false, PK, 3, 3, false, NONE, 0, 2},
    {FMT_KS_SPOG, D, false, false, PK, 4, 4, false, SIG, 1, 0},
    {FMT_KS_POSG, D, false, false, PK, 4, 4, false, NONE, 0, 0},
    {FMT_KS_OSPG, D, false, false, PK, 4, 4, false, SIG, 2, 0},
    {FMT_KS_GSPO, D, false, false, PK, 4, 4, false, NONE, 0, 0},
    {FMT_KS_GRAPHS, D, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_TERM2ID, DICT, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_ID2TERM, DICT, false, false, PK, 1, 1, true, NONE, 0, 0},
    {FMT_KS_CATALOG, D, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_NAMES, DICT, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_NAMEID, DICT, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_STATDELTA, D, true, false, PK, 4, 4, true, NONE, 0, 0},
    {FMT_KS_HIST, D, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_FT_TERM, DICT, false, true, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_FT_POST, D, false, true, PK, 2, 2, true, NONE, 0, 0},
    {FMT_KS_FT_DOC, D, false, true, PK, 1, 1, true, NONE, 0, 0},
    {FMT_KS_FT_OWNER, D, false, true, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_FT_STAT, D, true, true, PK, 2, 2, true, NONE, 0, 0},
    {FMT_KS_VEC_CENT, D, false, true, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_VEC_LIST, D, false, true, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_VEC_OWNER, D, false, true, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_JOB, D, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_JOBSTATE, D, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_JOBOUT, D, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_STATUS, M, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_TREEDIR, M, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_SEQ, M, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_FREED, M, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_STAGED, M, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_DRAIN, M, false, false, SL, 0, 0, false, NONE, 0, 0},
    {FMT_KS_OWNER, M, false, false, SL, 0, 0, false, NONE, 0, 0},
};

const struct fmt_keyspace_info *fmt_keyspace(uint16_t tag)
{
    for (uint32_t i = 0; i < sizeof registry / sizeof registry[0]; i++)
        if (registry[i].tag == tag) return &registry[i];
    return nullptr;
}
