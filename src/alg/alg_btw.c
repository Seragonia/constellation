/* betweenness: Brandes from each source, with exact path counts, distances and sums. */
#include <math.h>

#include "alg_internal.h"

enum : uint8_t { BTW_SOURCE, BTW_FORWARD, BTW_PULL, BTW_EMIT };

/* A count is `small` while len is 0, else len limbs from limb off of the heap; cap is the limbs the node owns there, a
 * multiple of a chunk, 0 when the limbs are shared with the settled node it was copied from. */
struct btw_node {
    uint64_t stamp; /* source ordinal + 1 */
    uint64_t hops;  /* unweighted: distance; weighted: 1 once settled */
    uint64_t small, off, len, cap;
    double delta;
};

enum : uint32_t { BTW_DIST = VAL_XACC36_BYTES, BTW_ENTRY = VAL_XACC36_BYTES + 8, LIMB_CHUNK = 64 };

/* One heap chunk read once for the limbs a pass takes from it in order, so a pass costs one array read per chunk. */
struct limb_cache {
    uint64_t chunk;
    bool loaded;
    uint64_t limb[LIMB_CHUNK];
};

struct btw {
    struct pc_array node;   /* btw_node */
    struct pc_array dist;   /* weighted: exact distance encodings */
    struct pc_array order;  /* ranks in settle order */
    struct pc_array heap;   /* chunks of limbs of large counts, reset per source */
    struct pc_array result; /* exact sums over sources */
    struct pc_queue queue;
    struct pc_pq pq;
    struct alg_edge_iter it;
    struct val_xacc36 acc;
    uint64_t at, stamp, source, cur, n_order, heap_top;
    struct pc_array ranks;
    uint64_t n_ranks;
    uint8_t phase;
    bool weighted, it_open;
    double delta_sum;
    struct btw_node cur_node;
    uint8_t cur_dist[BTW_DIST];
    uint8_t entry[BTW_ENTRY];
};

// cppcheck-suppress constParameterCallback ; the alg_desc plan signature
static cn_status btw_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(alg_opts_check(core, nullptr, 0));
    bool weighted = core->args.weight_prop != 0;
    out->state_bytes = (sizeof(struct btw_node) + 8 + VAL_XACC36_BYTES + (weighted ? BTW_DIST : 0)) * core->est_nodes;
    out->page_reads_per_pass = 2 * core->est_rels;
    out->passes = core->all_sources ? core->est_nodes : core->n_sources;
    out->rows_lo = core->est_nodes;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status btw_start(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    struct btw *btw = alg_self(run);
    uint64_t n = core->n_nodes;
    btw->weighted = core->args.weight_prop != 0;
    if (!core->all_sources) CN_TRY(alg_sources(run, &btw->ranks, &btw->n_ranks));
    CN_TRY(alg_state_array(run, &btw->node, n, sizeof(struct btw_node), false));
    if (btw->weighted) CN_TRY(alg_state_array(run, &btw->dist, n, BTW_DIST, false));
    CN_TRY(alg_state_array(run, &btw->order, n, 8, false));
    CN_TRY(alg_state_array(run, &btw->heap, 0, LIMB_CHUNK * 8, false));
    return alg_state_array(run, &btw->result, n, VAL_XACC36_BYTES, true);
}

/* The result keeps encodings with the top bit flipped, so an unwritten element reads as the zero sum. */
static cn_status result_get(struct btw *btw, uint64_t rank)
{
    uint8_t enc[VAL_XACC36_BYTES];
    CN_TRY(alg_get(&btw->result, rank, enc));
    enc[0] ^= 0x80;
    val_xacc_decode(enc, &btw->acc);
    return CN_OK;
}

static cn_status result_put(struct btw *btw, uint64_t rank)
{
    uint8_t enc[VAL_XACC36_BYTES];
    if (!val_xacc_encode(&btw->acc, enc)) return CN_ERR_INTERNAL;
    enc[0] ^= 0x80;
    return alg_set(&btw->result, rank, enc);
}

/* Counts. */

static cn_status limb(struct btw *btw, struct limb_cache *cache, const struct btw_node *cnt, uint64_t idx,
                      uint64_t *out)
{
    if (cnt->len == 0) {
        *out = idx == 0 ? cnt->small : 0;
        return CN_OK;
    }
    if (idx >= cnt->len) {
        *out = 0;
        return CN_OK;
    }
    uint64_t pos = cnt->off + idx;
    if (!cache->loaded || cache->chunk != pos / LIMB_CHUNK) {
        CN_TRY(alg_get(&btw->heap, pos / LIMB_CHUNK, cache->limb));
        cache->chunk = pos / LIMB_CHUNK;
        cache->loaded = true;
    }
    *out = cache->limb[pos % LIMB_CHUNK];
    return CN_OK;
}

static uint64_t limbs_of(const struct btw_node *cnt)
{
    return cnt->len == 0 ? 1 : cnt->len;
}

/* dest += from. */
static cn_status count_add(struct btw *btw, struct btw_node *dest, const struct btw_node *from)
{
    if (dest->len == 0 && from->len == 0 && dest->small <= UINT64_MAX - from->small) {
        dest->small += from->small;
        return CN_OK;
    }
    uint64_t n = (limbs_of(dest) > limbs_of(from) ? limbs_of(dest) : limbs_of(from)) + 1;
    uint64_t off = dest->cap >= n ? dest->off : btw->heap_top;
    uint64_t carry = 0;
    struct limb_cache dest_cache = {0}, from_cache = {0};
    uint64_t out[LIMB_CHUNK] = {0};
    for (uint64_t i = 0; i < n; i++) {
        uint64_t lhs = 0, rhs = 0;
        CN_TRY(limb(btw, &dest_cache, dest, i, &lhs));
        CN_TRY(limb(btw, &from_cache, from, i, &rhs));
        unsigned __int128 sum = (unsigned __int128)lhs + rhs + carry;
        out[i % LIMB_CHUNK] = (uint64_t)sum;
        carry = (uint64_t)(sum >> 64);
        if (i % LIMB_CHUNK == LIMB_CHUNK - 1 || i == n - 1) {
            CN_TRY(alg_set(&btw->heap, (off + i) / LIMB_CHUNK, out));
            memset(out, 0, sizeof out);
        }
    }
    if (dest->cap < n) {
        dest->cap = (n + LIMB_CHUNK - 1) / LIMB_CHUNK * LIMB_CHUNK;
        btw->heap_top += dest->cap;
    }
    dest->off = off;
    dest->len = n;
    return CN_OK;
}

static cn_status count_bits(struct btw *btw, const struct btw_node *cnt, uint64_t *bits)
{
    struct limb_cache cache = {0};
    for (uint64_t i = limbs_of(cnt); i > 0; i--) {
        uint64_t lhs = 0;
        CN_TRY(limb(btw, &cache, cnt, i - 1, &lhs));
        if (lhs != 0) {
            *bits = 64 * (i - 1) + (64 - (uint64_t)__builtin_clzll(lhs));
            return CN_OK;
        }
    }
    *bits = 0;
    return CN_OK;
}

/* The count's 64 bits from its leading one, its bit length bits. */
static cn_status count_top(struct btw *btw, const struct btw_node *cnt, uint64_t bits, uint64_t *top)
{
    struct limb_cache cache = {0};
    if (bits <= 64) {
        uint64_t low = 0;
        CN_TRY(limb(btw, &cache, cnt, 0, &low));
        *top = bits == 0 ? 0 : low << (64 - bits);
        return CN_OK;
    }
    uint64_t pos = bits - 64, low = 0, high = 0;
    CN_TRY(limb(btw, &cache, cnt, pos / 64, &low));
    CN_TRY(limb(btw, &cache, cnt, pos / 64 + 1, &high));
    *top = pos % 64 == 0 ? low : low >> (pos % 64) | high << (64 - pos % 64);
    return CN_OK;
}

/* The sign of num * 2^shift - quot * den, in one pass over the limbs. */
static cn_status ratio_sign(struct btw *btw, const struct btw_node *num, const struct btw_node *den, uint64_t shift,
                            uint64_t quot, int *sign)
{
    uint64_t words = shift / 64, bits = shift % 64, prev = 0, carry = 0, borrow = 0;
    bool nonzero = false;
    struct limb_cache num_cache = {0}, den_cache = {0};
    for (uint64_t i = 0; i < limbs_of(den) + 2; i++) {
        uint64_t high = 0, dlimb = 0;
        if (i >= words) CN_TRY(limb(btw, &num_cache, num, i - words, &high));
        uint64_t word = bits == 0 ? high : high << bits | prev >> (64 - bits);
        prev = high;
        CN_TRY(limb(btw, &den_cache, den, i, &dlimb));
        unsigned __int128 prod = (unsigned __int128)quot * dlimb + carry;
        carry = (uint64_t)(prod >> 64);
        unsigned __int128 diff = (unsigned __int128)word - (uint64_t)prod - borrow;
        borrow = (uint64_t)(diff >> 64) & 1;
        nonzero = nonzero || (uint64_t)diff != 0;
    }
    *sign = borrow != 0 ? -1 : nonzero ? 1 : 0;
    return CN_OK;
}

/* hi * 2^64 + lo over den, hi < den: the target has no 128-bit division. */
static uint64_t div_128_64(uint64_t high, uint64_t low, uint64_t den)
{
    unsigned __int128 rem = high;
    uint64_t quot = 0;
    for (int bit = 63; bit >= 0; bit--) {
        rem = rem << 1 | (low >> bit & 1);
        quot <<= 1;
        if (rem >= den) {
            rem -= den;
            quot |= 1;
        }
    }
    return quot;
}

/* num / den correctly rounded, 0 < num <= den. The leading 64 bits of each give the 55-bit quotient within one; two
 * passes over the limbs settle it and whether a remainder is left; then round to nearest even at the precision the
 * exponent leaves (subnormals included). */
static cn_status count_ratio(struct btw *btw, const struct btw_node *num, const struct btw_node *den, double *out)
{
    const uint64_t exact = 1ull << 53;
    if (num->len == 0 && den->len == 0 && num->small <= exact && den->small <= exact) {
        *out = (double)num->small / (double)den->small;
        return CN_OK;
    }
    uint64_t num_bits = 0, den_bits = 0, num_top = 0, den_top = 0;
    CN_TRY(count_bits(btw, num, &num_bits));
    CN_TRY(count_bits(btw, den, &den_bits));
    CN_TRY(count_top(btw, num, num_bits, &num_top));
    CN_TRY(count_top(btw, den, den_bits, &den_top));
    // num aligned to den's length; one more doubling when it is still below den keeps 55 quotient bits.
    uint64_t shift = den_bits - num_bits;
    int sign = num_top > den_top ? 1 : -1;
    if (num_top == den_top) CN_TRY(ratio_sign(btw, num, den, shift, 1, &sign));
    if (sign < 0) shift++;
    uint32_t lift = sign < 0 ? 55 : 54;
    uint64_t quot = div_128_64(num_top >> (64 - lift), num_top << lift, den_top);
    CN_TRY(ratio_sign(btw, num, den, shift + 54, quot, &sign));
    if (sign < 0) {
        quot--;
        CN_TRY(ratio_sign(btw, num, den, shift + 54, quot, &sign));
    } else if (sign > 0) {
        int next = 0;
        CN_TRY(ratio_sign(btw, num, den, shift + 54, quot + 1, &next));
        if (next >= 0) {
            quot++;
            sign = next;
        }
    }
    bool sticky = sign != 0;
    // The value is quot * 2^(-shift - 54), quot in [2^54, 2^55).
    int64_t exp = -(int64_t)shift;
    int64_t prec = exp >= -1022 ? 53 : 53 + (exp + 1022);
    if (prec <= 0) {
        bool above_half = prec == 0 && (quot != 1ull << 54 || sticky);
        *out = above_half ? ldexp(1.0, -1074) : 0.0;
        return CN_OK;
    }
    uint32_t drop = (uint32_t)(55 - prec);
    uint64_t mant = quot >> drop, rest = quot & ((1ull << drop) - 1), half = 1ull << (drop - 1);
    if (rest > half || (rest == half && (sticky || (mant & 1) != 0))) mant++;
    *out = ldexp((double)mant, (int)(exp - prec + 1));
    return CN_OK;
}

/* Forward: hop-count breadth first, or Dijkstra over exact sums. */

static cn_status btw_push(struct btw *btw, uint64_t rank, const uint8_t *dist)
{
    if (!btw->weighted) return pc_queue_push(&btw->queue, &rank);
    memcpy(btw->entry, dist, BTW_DIST);
    alg_be64(btw->entry + BTW_DIST, rank);
    return pc_pq_push(&btw->pq, btw->entry);
}

static cn_status btw_source(struct alg_run *run, struct btw *btw)
{
    struct alg_core *core = alg_core_of(run);
    uint64_t total = core->all_sources ? core->n_nodes : btw->n_ranks;
    if (btw->at == total) {
        btw->at = 0;
        btw->phase = BTW_EMIT;
        return CN_OK;
    }
    btw->source = btw->at;
    if (!core->all_sources) CN_TRY(alg_get_u64(&btw->ranks, btw->at, &btw->source));
    btw->at++;
    btw->stamp++;
    btw->n_order = btw->heap_top = 0;
    if (btw->weighted)
        CN_TRY(alg_state_pq(run, &btw->pq, BTW_ENTRY));
    else
        CN_TRY(alg_state_queue(run, &btw->queue, 8));
    const struct btw_node src = {.stamp = btw->stamp, .small = 1};
    CN_TRY(alg_set(&btw->node, btw->source, &src));
    const struct val_xacc36 zero = {0};
    if (!val_xacc_encode(&zero, btw->cur_dist)) return CN_ERR_INTERNAL;
    if (btw->weighted) CN_TRY(alg_set(&btw->dist, btw->source, btw->cur_dist));
    if (!btw->weighted) CN_TRY(alg_set_u64(&btw->order, btw->n_order++, btw->source));
    CN_TRY(btw_push(btw, btw->source, btw->cur_dist));
    btw->phase = BTW_FORWARD;
    return CN_OK;
}

/* The next node to expand; false at the end of the source. */
static cn_status btw_pop(struct alg_run *run, struct btw *btw, bool *got)
{
    *got = false;
    for (;;) {
        cn_status status = btw->weighted ? pc_pq_pop_min(&btw->pq, btw->entry) : pc_queue_pop(&btw->queue, &btw->cur);
        if (status == CN_EOF) {
            alg_state_close(run, btw->weighted ? (void *)&btw->pq : (void *)&btw->queue);
            return CN_OK;
        }
        CN_TRY(status);
        if (!btw->weighted) break;
        btw->cur = alg_rd_be64(btw->entry + BTW_DIST);
        CN_TRY(alg_get(&btw->node, btw->cur, &btw->cur_node));
        CN_TRY(alg_get(&btw->dist, btw->cur, btw->cur_dist));
        if (btw->cur_node.hops != 0 || memcmp(btw->cur_dist, btw->entry, BTW_DIST) != 0) continue;
        btw->cur_node.hops = 1;
        CN_TRY(alg_set(&btw->node, btw->cur, &btw->cur_node));
        CN_TRY(alg_set_u64(&btw->order, btw->n_order++, btw->cur));
        break;
    }
    CN_TRY(alg_get(&btw->node, btw->cur, &btw->cur_node));
    if (btw->weighted) CN_TRY(alg_get(&btw->dist, btw->cur, btw->cur_dist));
    *got = true;
    return CN_OK;
}

/* The exact distance through the current node along edge, encoded. */
static cn_status btw_through(struct alg_core *core, struct btw *btw, const struct alg_edge *edge, uint8_t *out)
{
    double wgt = 0;
    CN_TRY(alg_weight_checked(core, edge, ALG_W_POSITIVE, &wgt));
    val_xacc_decode(btw->cur_dist, &btw->acc);
    val_xacc_add(&btw->acc, wgt);
    if (!val_xacc_encode(&btw->acc, out)) return CN_ERR_INTERNAL;
    return CN_OK;
}

static cn_status btw_relax(struct alg_core *core, struct btw *btw, const struct alg_edge *edge)
{
    struct btw_node nbr;
    CN_TRY(alg_get(&btw->node, edge->dst, &nbr));
    bool seen = nbr.stamp == btw->stamp;
    if (!btw->weighted) {
        if (!seen) {
            nbr = (struct btw_node){.stamp = btw->stamp, .hops = btw->cur_node.hops + 1};
            CN_TRY(alg_set_u64(&btw->order, btw->n_order++, edge->dst));
            CN_TRY(pc_queue_push(&btw->queue, &edge->dst));
        }
        if (nbr.hops != btw->cur_node.hops + 1) return CN_OK;
        CN_TRY(count_add(btw, &nbr, &btw->cur_node));
        return alg_set(&btw->node, edge->dst, &nbr);
    }
    uint8_t *next = btw->entry; /* free until the next pop */
    CN_TRY(btw_through(core, btw, edge, next));
    int cmp = 1;
    if (seen) {
        uint8_t have[BTW_DIST];
        CN_TRY(alg_get(&btw->dist, edge->dst, have));
        cmp = memcmp(have, next, BTW_DIST);
    }
    if (seen && nbr.hops != 0) return CN_OK;
    if (!seen || cmp > 0) {
        nbr = (struct btw_node){
            .stamp = btw->stamp, .small = btw->cur_node.small, .off = btw->cur_node.off, .len = btw->cur_node.len};
        CN_TRY(alg_set(&btw->dist, edge->dst, next));
        CN_TRY(alg_set(&btw->node, edge->dst, &nbr));
        uint8_t key[BTW_DIST];
        memcpy(key, next, BTW_DIST);
        return btw_push(btw, edge->dst, key);
    }
    if (cmp < 0) return CN_OK;
    CN_TRY(count_add(btw, &nbr, &btw->cur_node));
    return alg_set(&btw->node, edge->dst, &nbr);
}

static cn_status btw_forward(struct alg_run *run, struct btw *btw, struct sch_wait_desc *wait)
{
    struct alg_core *core = alg_core_of(run);
    if (!btw->it_open) {
        bool got = false;
        CN_TRY(btw_pop(run, btw, &got));
        if (!got) {
            btw->cur = btw->n_order;
            btw->phase = BTW_PULL;
            return CN_OK;
        }
        CN_TRY(alg_edges_open(run, &btw->it, btw->cur, core->args.dir));
        btw->it_open = true;
        return CN_OK;
    }
    struct alg_edge edge;
    cn_status status = alg_edges_next(&btw->it, wait, &edge);
    if (status == CN_EOF) {
        alg_edges_close(&btw->it);
        btw->it_open = false;
        return CN_OK;
    }
    CN_TRY(status);
    if (edge.dst == btw->cur) return CN_OK;
    return btw_relax(core, btw, &edge);
}

/* Pull: v in reverse settle order sums its successors' shares in adjacency order. */
static cn_status btw_pull(struct alg_run *run, struct btw *btw, struct sch_wait_desc *wait)
{
    struct alg_core *core = alg_core_of(run);
    if (!btw->it_open) {
        if (btw->cur == 0) {
            btw->phase = BTW_SOURCE;
            alg_unit_end(run);
            return CN_OK;
        }
        uint64_t val = 0;
        CN_TRY(alg_get_u64(&btw->order, btw->cur - 1, &val));
        CN_TRY(alg_get(&btw->node, val, &btw->cur_node));
        if (btw->weighted) CN_TRY(alg_get(&btw->dist, val, btw->cur_dist));
        CN_TRY(alg_edges_open(run, &btw->it, val, core->args.dir));
        btw->it_open = true;
        btw->delta_sum = 0.0;
        return CN_OK;
    }
    uint64_t val = 0;
    CN_TRY(alg_get_u64(&btw->order, btw->cur - 1, &val));
    struct alg_edge edge;
    cn_status status = alg_edges_next(&btw->it, wait, &edge);
    if (status == CN_EOF) {
        alg_edges_close(&btw->it);
        btw->it_open = false;
        btw->cur--;
        btw->cur_node.delta = btw->delta_sum;
        CN_TRY(alg_set(&btw->node, val, &btw->cur_node));
        if (val == btw->source) return CN_OK;
        CN_TRY(result_get(btw, val));
        val_xacc_add(&btw->acc, btw->delta_sum);
        return result_put(btw, val);
    }
    CN_TRY(status);
    if (edge.dst == val) return CN_OK;
    struct btw_node nbr;
    CN_TRY(alg_get(&btw->node, edge.dst, &nbr));
    if (nbr.stamp != btw->stamp) return CN_OK;
    if (!btw->weighted) {
        if (nbr.hops != btw->cur_node.hops + 1) return CN_OK;
    } else {
        uint8_t have[BTW_DIST];
        CN_TRY(btw_through(core, btw, &edge, btw->entry));
        CN_TRY(alg_get(&btw->dist, edge.dst, have));
        if (memcmp(have, btw->entry, BTW_DIST) != 0) return CN_OK;
    }
    double ratio = 0;
    CN_TRY(count_ratio(btw, &btw->cur_node, &nbr, &ratio));
    btw->delta_sum += ratio * (1.0 + nbr.delta);
    return CN_OK;
}

static cn_status btw_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct btw *btw = alg_self(run);
    while (!*done && !alg_tick(core)) {
        switch (btw->phase) {
        case BTW_SOURCE: CN_TRY(btw_source(run, btw)); break;
        case BTW_FORWARD: CN_TRY(btw_forward(run, btw, wait)); break;
        case BTW_PULL: CN_TRY(btw_pull(run, btw, wait)); break;
        default: {
            if (btw->at == core->n_nodes) {
                *done = true;
                return CN_OK;
            }
            CN_TRY(result_get(btw, btw->at));
            val_ref row[2] = {{0}, alg_float_value(val_xacc_round(&btw->acc))};
            CN_TRY(alg_node_value(core, btw->at, &row[0]));
            btw->at++;
            ALG_EMIT(run, row, 2);
        }
        }
    }
    return CN_OK;
}

static const struct func_column btw_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                              ALG_COL("score", FMT_TAG_FLOAT, false)};
const struct alg_desc alg_betweenness = {"betweenness",      2,        ALG_EXACT, btw_cols, 2,
                                         sizeof(struct btw), btw_plan, btw_start, btw_step};
