/* Integers, floats and decimals compare and key as one exact number line. */
#include <stdio.h>
#include <string.h>

#include "cn_test.h"
#include "val_lit.h"

static struct val_ctx ctx;

/* Groups of equal numbers in ascending order, checked against Python's Decimal of each value. */
static const char *const groups[][4] = {
    {"-Inf"},
    {"d-1e400"},
    {"-9223372036854775808", "-9.223372036854775808e18", "d-9223372036854775808"},
    {"-1.5", "d-1.50"},
    {"-1", "-1.0", "d-1"},
    {"d-0.5"},
    {"-0.0", "0", "d0", "d-0.000"},
    {"4.9e-324",
     "d4."
     "94065645841246544176568792868221372365059802614324764425585682500675507270208751865299836361635992379796564695445"
     "71773092665671035593979639877479601078187812630071319031140452784581716784898210368871863605699873072305000638740"
     "91535649843873124733972731696151400317153853980741262385655911710266585566867681870395603106249319452715914924553"
     "29305456544401127480129709999541931989409080416563324524757147869014726780159355238611550134803526493472019379026"
     "81071074917033322268447533357208324319360923828934583680601060115061698097530783422773183292479049825247307763759"
     "27247874656084778203734469699533647017972677717585125660551199131504891101451037862738167250955837389733598993664"
     "809941164205702637090279242767544565229087538682506419718265533447265625E-324"},
    {"1e-323"},
    {"2.2250738585072014e-308"},
    {"d0.1"},
    {"0.1"},
    {"1", "1.0", "d1.00", "d0.001e3"},
    {"9007199254740992", "9007199254740992.0"},
    {"9007199254740993", "d9007199254740993"},
    {"9007199254740994.0"},
    {"9223372036854775807"},
    {"9.223372036854775808e18", "d9223372036854775808"},
    {"d1e400", "d10e399"},
    {"Inf"},
    {"NaN"},
};
enum { N_GROUPS = sizeof groups / sizeof groups[0] };

static int8_t key_order(const val_ref *first, const val_ref *second)
{
    static uint8_t left[LIT_BYTES];
    static uint8_t right[LIT_BYTES];
    uint32_t left_len = lit_key(first, left, sizeof left);
    uint32_t right_len = lit_key(second, right, sizeof right);
    return (int8_t)lit_bytes_order(left, left_len, right, right_len);
}

CN_TEST(u_val_numbers)
{
    for (uint32_t gi = 0; gi < N_GROUPS; gi++) {
        for (uint32_t i = 0; i < 4 && groups[gi][i] != nullptr; i++) {
            for (uint32_t gj = 0; gj < N_GROUPS; gj++) {
                for (uint32_t j = 0; j < 4 && groups[gj][j] != nullptr; j++) {
                    val_ref first = lit(groups[gi][i]);
                    val_ref second = lit(groups[gj][j]);
                    int want = (gi > gj) - (gi < gj);
                    bool nan = gi == N_GROUPS - 1 || gj == N_GROUPS - 1;
                    int8_t ord = 0;
                    int8_t tri = 0;
                    uint8_t rel = 0;
                    CN_CHECK(val_compare(&first, &second, VAL_CMP_CYPHER, &ctx, &ord, &rel) == CN_OK);
                    CN_CHECK(val_equal(&first, &second, VAL_CMP_CYPHER, &ctx, &tri) == CN_OK);
                    if (ord != want) printf("  %s vs %s: %d\n", groups[gi][i], groups[gj][j], ord);
                    CN_CHECK(ord == want && key_order(&first, &second) == want);
                    CN_CHECK(tri == (want == 0 && !nan));
                    CN_CHECK(rel == (nan        ? VAL_REL_UNORDERED
                                     : want < 0 ? VAL_REL_LT
                                     : want > 0 ? VAL_REL_GT
                                                : VAL_REL_EQ));
                }
            }
        }
    }
    // Every NaN payload and sign is one value.
    val_ref quiet = lit("NaN");
    val_ref other = quiet;
    uint64_t bits = 0xFFF0000000000001;
    memcpy(&other.u.f, &bits, sizeof bits);
    CN_CHECK(key_order(&quiet, &other) == 0);
}
