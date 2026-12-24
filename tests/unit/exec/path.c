#include "cn_test.h"
#include "exec_test.h"
#include "refused.h"
#include "store_double.h"

#include <stdlib.h>

enum : uint64_t { GRAPH = 3, T1 = 21, T2 = 22, REL_BASE = 500 };
enum : uint32_t {
    NODE_TAGS = 1u << FMT_TAG_NODE,
    REL_TAGS = 1u << FMT_TAG_RELATIONSHIP,
    PATH_TAGS = 1u << FMT_TAG_PATH,
    LIST_TAGS = 1u << FMT_TAG_LIST,
    TERM_TAGS = 1u << FMT_TAG_STRING,
    ROWS_MAX = 20000,
    TEXT_MAX = 4u << 20,
    HOPS_MAX = 16,
    WANT_MAX = 1u << 18,
    WANT_TEXT = 1u << 24,
    MOVES_MAX = 8,
};

static struct exec_test fixture;
static uint8_t fake_txn;

/* The graph as the oracle sees it: rel i has id REL_BASE + i, as in the store double. */
static struct {
    uint32_t n_nodes, n_rels;
    uint64_t src[64], dst[64], type[64];
} net;

static void graph_reset(uint32_t n_nodes)
{
    sd_reset();
    net.n_nodes = n_nodes;
    net.n_rels = 0;
    for (uint64_t id = 1; id <= n_nodes; id++) sd_node_add(GRAPH, id);
}

static void rel(uint64_t src, uint64_t type, uint64_t dst)
{
    sd_rel_add(GRAPH, src, type, dst);
    if (net.n_rels < 64) {
        net.src[net.n_rels] = src;
        net.dst[net.n_rels] = dst;
        net.type[net.n_rels] = type;
    }
    net.n_rels++;
}

/* An automaton: moves over a type (0: any) in a direction (0: no relationship), binding columns as 1 + the index in the
 * search's bindings (0: none). */
struct move {
    uint32_t from, to;
    uint8_t dir;
    uint64_t type;
    uint32_t rel_bind, node_bind;
    plan_ref predicate, row_predicate;
};
struct automaton {
    uint32_t n_moves;
    uint64_t accepting; /* bit per state */
    struct move moves[MOVES_MAX];
};

/* *lo..hi over one type and direction: states 0 to hi. */
static struct automaton chain(uint32_t low, uint32_t high, uint8_t dir, uint64_t type)
{
    struct automaton aut = {0};
    for (uint32_t i = 0; i < high; i++)
        aut.moves[aut.n_moves++] = (struct move){.from = i, .to = i + 1, .dir = dir, .type = type};
    for (uint32_t i = low; i <= high; i++) aut.accepting |= 1ull << i;
    return aut;
}

/* *lo.. : lo moves, then a loop on the last state. */
static struct automaton loop(uint32_t low, uint8_t dir, uint64_t type)
{
    struct automaton aut = chain(low, low, dir, type);
    aut.moves[aut.n_moves++] = (struct move){.from = low, .to = low, .dir = dir, .type = type};
    return aut;
}

static plan_ref type_label(uint64_t id)
{
    return exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, id, 0, 0);
}

static plan_ref node_const(uint64_t id)
{
    val_ref value = exec_element(FMT_TAG_NODE, (const uint64_t[]){GRAPH, id}, 2);
    return exec_test_const(&fixture, &value);
}

static plan_ref rel_const(uint32_t index)
{
    val_ref value =
        exec_element(FMT_TAG_RELATIONSHIP,
                     (const uint64_t[]){GRAPH, net.src[index], net.type[index], net.dst[index], REL_BASE + index}, 5);
    return exec_test_const(&fixture, &value);
}

static plan_ref ints(uint32_t n, const uint64_t *values)
{
    plan_ref list = 0;
    for (uint32_t i = 0; i < n; i++)
        if (plan_list_append(&fixture.arena, &list, values[i]) != CN_OK) return 0;
    return list;
}

/* Values of n_rows rows of n_in cells, a PathSearch with params over a, then Result over every column. */
static plan_ref path_plan(uint32_t n_rows, uint32_t n_in, const plan_ref *cells, const uint32_t *in_tags,
                          const struct automaton *aut, struct plan_path_search params, uint32_t n_out,
                          const uint32_t *out_tags)
{
    plan_ref root = exec_test_values(&fixture, n_rows, n_in, cells, in_tags);
    plan_ref transitions = 0, accepting = 0;
    for (uint32_t i = 0; i < aut->n_moves; i++) {
        const struct move *mov = &aut->moves[i];
        struct plan_path_transition trans = {.from_state = mov->from,
                                             .to_state = mov->to,
                                             .direction = mov->dir,
                                             .rel_binding = mov->rel_bind,
                                             .types = mov->type == 0 ? 0 : type_label(mov->type),
                                             .predicate = mov->predicate,
                                             .node_bindings =
                                                 mov->node_bind == 0 ? 0 : ints(1, (const uint64_t[]){mov->node_bind}),
                                             .row_predicate = mov->row_predicate};
        if (plan_list_append(&fixture.arena, &transitions, exec_test_object(&fixture, &trans, sizeof trans)) != CN_OK)
            return 0;
    }
    for (uint32_t state = 0; state < 64; state++)
        if ((aut->accepting >> state & 1) != 0 && plan_list_append(&fixture.arena, &accepting, state) != CN_OK)
            return 0;
    params.transitions = transitions;
    params.accepting = accepting;
    if (params.graph == 0) params.graph = GRAPH;
    root = exec_test_node(&fixture, PLAN_OP_PATH_SEARCH, root, &params, sizeof params, n_out, out_tags);
    return exec_test_result(&fixture, root, n_out, out_tags);
}

/* Result rows as text. */
static struct {
    char text[TEXT_MAX];
    size_t len;
    uint32_t n;
    uint32_t at[ROWS_MAX];
} res;
static uint8_t big[1u << 20];

static void put(const char *fmt, uint64_t arg)
{
    int n = snprintf(res.text + res.len, TEXT_MAX - res.len, fmt, (unsigned long long)arg);
    if (n > 0 && (size_t)n < TEXT_MAX - res.len) res.len += (size_t)n;
}

static void put_char(char chr)
{
    if (res.len < TEXT_MAX) res.text[res.len++] = chr;
}

static void put_text(const char *text)
{
    size_t n = strlen(text);
    if (n < TEXT_MAX - res.len) {
        memcpy(res.text + res.len, text, n);
        res.len += n;
    }
}

/* A path body: the count, the first node, then for each step the relationship, its direction and the node, as
 * 1-500-2. */
static void put_path(const uint8_t *ptr, const uint8_t *end)
{
    base_cursor cursor = {ptr, end};
    uint64_t count = 0;
    if (!base_rd_leb128(&cursor, &count) || base_cursor_remaining(&cursor) != 16 + count * 57) {
        put_text("?path");
        return;
    }
    put("%llu", exec_u64_at(cursor.p, 1));
    for (uint64_t i = 0; i < count; i++) {
        const uint8_t *step = cursor.p + 16 + i * 57;
        put("-%llu", exec_u64_at(step, 4));
        put("-%llu", exec_u64_at(step + 41, 1));
    }
}

/* The items of a list after its head. false for a broken head. */
static bool list_items(const val_ref *list, base_cursor *cursor, uint64_t *count)
{
    uint64_t bytes = 0;
    *cursor = (base_cursor){list->u.s.ptr, list->u.s.ptr + list->u.s.len};
    return base_rd_leb128(cursor, count) && base_rd_leb128(cursor, &bytes);
}

/* A list as [a|b], whose items may be lists one level deep at most, as a path over quads holds. */
static void put_scalar(const val_ref *val);
static void put_list(const val_ref *val)
{
    base_cursor cursor, inner;
    uint64_t count = 0, n_inner = 0;
    put_text("[");
    if (!list_items(val, &cursor, &count)) count = 0;
    for (uint64_t i = 0; i < count; i++) {
        val_ref item;
        if (!val_decode(&cursor, &item)) break;
        if (i > 0) put_text("|");
        if (item.tag != FMT_TAG_LIST) {
            put_scalar(&item);
            continue;
        }
        put_text("[");
        if (!list_items(&item, &inner, &n_inner)) n_inner = 0;
        for (uint64_t j = 0; j < n_inner; j++) {
            val_ref sub;
            if (!val_decode(&inner, &sub)) break;
            if (j > 0) put_text("|");
            put_scalar(&sub);
        }
        put_text("]");
    }
    put_text("]");
}

static void put_scalar(const val_ref *val)
{
    switch (val->tag) {
    case FMT_TAG_NODE: put("n%llu", exec_u64_at(val->u.raw, 1)); break;
    case FMT_TAG_RELATIONSHIP: put("r%llu", exec_u64_at(val->u.raw, 4)); break;
    case FMT_TAG_NULL: put_text("-"); break;
    case FMT_TAG_INTEGER: put("%llu", (uint64_t)val->u.i); break;
    case FMT_TAG_STRING:
        for (size_t i = 0; i < val->u.s.len; i++) put_char((char)val->u.s.ptr[i]);
        break;
    case FMT_TAG_PATH: put_path(val->u.s.ptr, val->u.s.ptr + val->u.s.len); break;
    case FMT_TAG_LOB_REF: {
        /* Only paths are large here. */
        lob_loc loc;
        memcpy(&loc, val->u.raw, sizeof loc);
        uint32_t len = 0;
        if (lob_read(fixture.ctx.run.pool, nullptr, &loc, 0, big, sizeof big, &len) == CN_OK)
            put_path(big, big + len);
        else
            put_text("?lob");
        break;
    }
    default: put("?%llu", val->tag);
    }
}

static void put_value(const val_ref *val)
{
    if (val->tag == FMT_TAG_LIST)
        put_list(val);
    else
        put_scalar(val);
}

static int row_cmp(const void *lhs, const void *rhs)
{
    return strcmp(res.text + *(const uint32_t *)lhs, res.text + *(const uint32_t *)rhs);
}

/* With parking set, run parks the statement after every turn and counts the parks that gave back slabs. */
static bool parking;
static uint32_t parks;

/* Runs root at grant slabs. The rows are in got, sorted when sorted is set. */
static cn_status run(plan_ref root, uint32_t grant, bool sorted)
{
    struct exec_stmt stmt;
    res.len = 0;
    res.n = 0;
    parks = 0;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, grant);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        const bool waits = exec_refusal.calls < exec_refusal.at;
        status = exec_stmt_turn(&stmt);
        const bool refused = waits && exec_refusal.calls >= exec_refusal.at; // called again as it is
        if (parking && !refused && (status == CN_OK || status == CN_WAIT || status == CN_PENDING)) {
            uint32_t before = tmp_test_slabs(&fixture.base);
            cn_status parked = CN_OK;
            for (bool done = false; !done && parked == CN_OK;) parked = exec_stmt_park_step(&stmt, &done);
            if (tmp_test_slabs(&fixture.base) < before) parks++;
            if (parked != CN_OK) status = parked;
        }
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        const struct exec_batch *batch = slab.ptr;
        for (uint32_t row = 0; row < batch->rows; row++) {
            if (res.n < ROWS_MAX) res.at[res.n++] = (uint32_t)res.len;
            for (uint32_t col = 0; col < batch->n_cols; col++) {
                uint8_t buf[FMT_INLINE_VALUE_MAX];
                val_ref val;
                if (exec_cell_read(&fixture.ctx, batch, col, row, buf, &val) != CN_OK) val = (val_ref){.tag = 0xff};
                if (col > 0) put_text(",");
                put_value(&val);
            }
            put_char(0);
        }
        exec_batch_unref(fixture.ctx.lobs, slab.ptr);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    }
    exec_stmt_close(&stmt);
    if (sorted) qsort(res.at, res.n, sizeof res.at[0], row_cmp);
    if (store_dbl.open_iters != 0) return CN_ERR_INTERNAL;
    return status == CN_EOF ? CN_OK : status;
}

/* The rows joined by ';' after sorting. */
static bool run_is(plan_ref root, const char *expect)
{
    cn_status status = run(root, 40, true);
    static char text[8192];
    size_t len = 0;
    text[0] = 0;
    for (uint32_t i = 0; i < res.n && len < sizeof text - 1; i++)
        len += (size_t)snprintf(text + len, sizeof text - len, "%s;", res.text + res.at[i]);
    bool same = status == CN_OK && strcmp(text, expect) == 0;
    // A statement refused at its open ends there.
    if (status == CN_ERR_NO_FRAME && store_dbl.refuse_at == 0) return true;
    if (!same) printf("  status %d got %s\n  want %s\n", (int)status, text, expect);
    return same;
}

/* The rows, and the same with each of the store's reads refused in turn. */
static bool rows_are(plan_ref root, const char *expect)
{
    bool same = run_is(root, expect), refused = same;
    for (uint32_t at = 1; same && refused; at++) {
        store_dbl.refuse_at = at;
        same = run_is(root, expect);
        refused = store_dbl.refuse_at == 0;
        store_dbl.refuse_at = 0;
        if (!same) printf("  with read %u refused\n", at);
    }
    return same;
}

/* The end that a test of the end leaves out, 0 for none. */
static uint64_t end_out;

/* A search from each of the listed starts to any end but end_out: its path in column 2. */
static plan_ref search(uint32_t n_starts, const uint64_t *starts, const struct automaton *aut, uint8_t mode,
                       uint8_t selector, uint64_t kth)
{
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, PATH_TAGS};
    plan_ref cells[64] = {0};
    for (uint32_t i = 0; i < n_starts; i++) cells[i] = node_const(starts[i]);
    struct plan_path_search params = {
        .from_col = 0, .to_col = 1, .path_col = 2, .mode = mode, .selector = selector, .k = kth};
    if (end_out != 0) {
        params.predicate = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_NE, 0, 0, 2, exec_test_col(&fixture, 1),
                                          node_const(end_out));
        params.end_predicate = true;
    }
    return path_plan(n_starts, 1, cells, tags, aut, params, 3, tags);
}

/* The same from one start to a bound end. */
static plan_ref search_to(uint64_t from, uint64_t dest, const struct automaton *aut, uint8_t mode, uint8_t selector,
                          uint64_t kth, plan_ref predicate)
{
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, PATH_TAGS};
    const plan_ref cells[] = {node_const(from), node_const(dest)};
    struct plan_path_search params = {.from_col = 0,
                                      .to_col = 1,
                                      .path_col = 2,
                                      .mode = mode,
                                      .selector = selector,
                                      .flags = PLAN_PARAM_TO_BOUND,
                                      .k = kth,
                                      .predicate = predicate};
    return path_plan(1, 2, cells, tags, aut, params, 3, tags);
}

/* Brute force: every accepted path of mode up to max_len relationships, as "n<start>,n<end>,<path>" rows. */
static struct {
    char text[WANT_TEXT];
    size_t len;
    uint32_t n;
    bool full;
    uint32_t at[WANT_MAX];
    uint32_t hops[WANT_MAX];
} want;

struct opath {
    uint32_t len;
    uint64_t nodes[HOPS_MAX + 1];
    uint32_t rels[HOPS_MAX];
};

static bool extends(const struct opath *path, uint8_t mode, uint32_t rid, uint64_t node)
{
    if (mode == PLAN_PATH_TRAIL)
        for (uint32_t i = 0; i < path->len; i++)
            if (path->rels[i] == rid) return false;
    if (mode == PLAN_PATH_ACYCLIC)
        for (uint32_t i = 0; i <= path->len; i++)
            if (path->nodes[i] == node) return false;
    if (mode == PLAN_PATH_SIMPLE) {
        if (path->len > 0 && path->nodes[path->len] == path->nodes[0]) return false;
        for (uint32_t i = 1; i <= path->len; i++)
            if (path->nodes[i] == node) return false;
    }
    return true;
}

static void record(const struct opath *path)
{
    if (path->nodes[path->len] == end_out) return;
    if (want.n == WANT_MAX || WANT_TEXT - want.len < 512) {
        want.full = true;
        return;
    }
    want.at[want.n++] = (uint32_t)want.len;
    want.len += (size_t)snprintf(want.text + want.len, sizeof want.text - want.len, "n%llu,n%llu,%llu",
                                 (unsigned long long)path->nodes[0], (unsigned long long)path->nodes[path->len],
                                 (unsigned long long)path->nodes[0]);
    for (uint32_t i = 0; i < path->len; i++)
        want.len +=
            (size_t)snprintf(want.text + want.len, sizeof want.text - want.len, "-%llu-%llu",
                             (unsigned long long)(REL_BASE + path->rels[i]), (unsigned long long)path->nodes[i + 1]);
    want.text[want.len++] = 0;
}

static void brute(const struct automaton *aut, uint8_t mode, uint32_t max_len, uint32_t state, struct opath *path)
{
    if ((aut->accepting >> state & 1) != 0) record(path);
    for (uint32_t mo = 0; mo < aut->n_moves; mo++) {
        const struct move *mov = &aut->moves[mo];
        if (mov->from != state) continue;
        if (mov->dir == 0) {
            brute(aut, mode, max_len, mov->to, path);
            continue;
        }
        if (path->len == max_len) continue;
        uint64_t pos = path->nodes[path->len];
        for (uint32_t ri = 0; ri < net.n_rels; ri++) {
            if (mov->type != 0 && net.type[ri] != mov->type) continue;
            for (uint32_t side = 0; side < 2; side++) {
                bool out = side == 0;
                if (out && mov->dir == PLAN_DIR_IN) continue;
                if (!out && mov->dir == PLAN_DIR_OUT) continue;
                if (out ? net.src[ri] != pos : net.dst[ri] != pos) continue;
                if (!out && mov->dir == PLAN_DIR_BOTH && net.src[ri] == net.dst[ri]) continue;
                uint64_t next = out ? net.dst[ri] : net.src[ri];
                if (!extends(path, mode, ri, next)) continue;
                path->rels[path->len] = ri;
                path->nodes[++path->len] = next;
                brute(aut, mode, max_len, mov->to, path);
                path->len--;
            }
        }
    }
}

static int want_cmp(const void *lhs, const void *rhs)
{
    return strcmp(want.text + *(const uint32_t *)lhs, want.text + *(const uint32_t *)rhs);
}

static size_t group_len(const char *row);
static uint32_t hops_of(const char *row);

/* The distinct accepted paths from each start, sorted. */
static void oracle(uint32_t n_starts, const uint64_t *starts, const struct automaton *aut, uint8_t mode,
                   uint32_t max_len)
{
    want.len = 0;
    want.n = 0;
    want.full = false;
    for (uint32_t i = 0; i < n_starts; i++) {
        struct opath path = {.nodes = {starts[i]}};
        brute(aut, mode, max_len, 0, &path);
    }
    qsort(want.at, want.n, sizeof want.at[0], want_cmp);
    uint32_t n = 0;
    for (uint32_t i = 0; i < want.n; i++) {
        if (n > 0 && strcmp(want.text + want.at[n - 1], want.text + want.at[i]) == 0) continue;
        want.at[n] = want.at[i];
        want.hops[n++] = hops_of(want.text + want.at[i]);
    }
    want.n = n;
}

static size_t group_len(const char *row)
{
    const char *comma = strchr(row, ',');
    comma = comma != nullptr ? strchr(comma + 1, ',') : nullptr;
    return comma != nullptr ? (size_t)(comma - row) : strlen(row);
}

static uint32_t hops_of(const char *row)
{
    uint32_t dashes = 0;
    for (const char *cp = row + group_len(row); *cp != 0; cp++) dashes += *cp == '-';
    return dashes / 2;
}

static size_t find_len;
static int find_cmp(const void *key, const void *pos)
{
    return strncmp(key, want.text + *(const uint32_t *)pos, find_len);
}

/* A row of want that starts with the n bytes of row. */
static const uint32_t *want_find(const char *row, size_t n)
{
    find_len = n;
    return bsearch(row, want.at, want.n, sizeof want.at[0], find_cmp);
}

/* Whether got, per (start, end), is what selector keeps of want's paths. Groups with a path past horizon hops, which
 * want may not hold, are left out. */
static bool selected(uint8_t selector, uint64_t kth, uint32_t horizon)
{
    bool ok = !want.full;
    for (uint32_t i = 0; i < res.n && ok; i++) {
        const char *row = res.text + res.at[i];
        if (hops_of(row) > horizon) continue;
        bool found = want_find(row, strlen(row) + 1) != nullptr;
        if (!found || (i > 0 && strcmp(row, res.text + res.at[i - 1]) == 0)) {
            printf("  unexpected or repeated row %s\n", row);
            ok = false;
        }
    }
    /* Per group of want: the lengths that it has, in order, and what got holds of it. */
    for (uint32_t j = 0; j < want.n && ok; j++) {
        const char *key = want.text + want.at[j];
        size_t klen = group_len(key);
        if (j > 0 && group_len(want.text + want.at[j - 1]) == klen &&
            memcmp(want.text + want.at[j - 1], key, klen) == 0)
            continue;
        uint32_t lens[HOPS_MAX + 1] = {0}, got_lens[HOPS_MAX + 1] = {0}, total = 0, n_got = 0;
        for (uint32_t xi = j; xi < want.n; xi++) {
            const char *row = want.text + want.at[xi];
            if (group_len(row) != klen || memcmp(row, key, klen) != 0) break;
            lens[want.hops[xi] <= HOPS_MAX ? want.hops[xi] : HOPS_MAX]++;
            total++;
        }
        uint32_t big_len = 0;
        bool beyond = false;
        for (uint32_t xi = 0; xi < res.n; xi++) {
            const char *row = res.text + res.at[xi];
            if (group_len(row) != klen || memcmp(row, key, klen) != 0) continue;
            uint32_t hops = hops_of(row);
            beyond = beyond || hops > horizon;
            if (hops > HOPS_MAX) big_len++;
            got_lens[hops <= HOPS_MAX ? hops : HOPS_MAX]++;
            n_got++;
        }
        if (beyond) continue;
        uint32_t first = 0;
        while (lens[first] == 0) first++;
        uint64_t expect = 0;
        bool lens_ok = big_len == 0;
        switch (selector) {
        case PLAN_SELECT_ALL: expect = total; break;
        case PLAN_SELECT_ANY_SHORTEST:
        case PLAN_SELECT_REACHABLE: expect = 1, lens_ok = lens_ok && got_lens[first] == 1; break;
        case PLAN_SELECT_ALL_SHORTEST: expect = lens[first], lens_ok = lens_ok && got_lens[first] == lens[first]; break;
        case PLAN_SELECT_ANY_K: expect = total < kth ? total : kth; break;
        case PLAN_SELECT_SHORTEST_K: {
            expect = total < kth ? total : kth;
            uint64_t left = expect;
            for (uint32_t hops = 0; hops <= HOPS_MAX; hops++) {
                uint64_t take = lens[hops] < left ? lens[hops] : left;
                if (got_lens[hops] != take) lens_ok = false;
                left -= take;
            }
            break;
        }
        default: {
            uint64_t groups = 0;
            for (uint32_t hops = 0; hops <= HOPS_MAX; hops++) {
                if (lens[hops] == 0) continue;
                bool inside = groups++ < kth;
                expect += inside ? lens[hops] : 0;
                if (got_lens[hops] != (inside ? lens[hops] : 0)) lens_ok = false;
            }
        }
        }
        if (n_got != expect || !lens_ok) {
            printf("  group %.*s: %u rows, want %llu of %u\n", (int)klen, key, n_got, (unsigned long long)expect,
                   total);
            ok = false;
        }
    }
    /* Every group of got is one of want's. */
    for (uint32_t i = 0; i < res.n && ok; i++) {
        const char *row = res.text + res.at[i];
        ok = hops_of(row) > horizon || want_find(row, group_len(row)) != nullptr;
    }
    return ok;
}

static uint64_t lcg;
static uint32_t rnd(uint32_t n)
{
    lcg = lcg * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(lcg >> 33) % n;
}

static void random_graph(uint64_t seed)
{
    lcg = seed;
    graph_reset(6);
    for (uint32_t i = 0; i < 11; i++) rel(1 + rnd(6), rnd(3) == 0 ? T2 : T1, 1 + rnd(6));
}

/* Automata for the random graphs. The first two stay finite in WALK mode. */
static uint32_t automata(struct automaton *out)
{
    out[0] = chain(1, 3, PLAN_DIR_OUT, T1);
    out[1] = chain(0, 3, PLAN_DIR_BOTH, 0);
    out[2] = loop(1, PLAN_DIR_BOTH, 0);
    out[3] = loop(2, PLAN_DIR_IN, T1);
    out[4] = (struct automaton){.n_moves = 2,
                                .accepting = 1u << 1,
                                .moves = {{.from = 0, .to = 1, .dir = PLAN_DIR_OUT, .type = T1},
                                          {.from = 1, .to = 0, .dir = PLAN_DIR_OUT, .type = T2}}};
    out[5] = (struct automaton){.n_moves = 4,
                                .accepting = 1u << 1 | 1u << 3,
                                .moves = {{.from = 0, .to = 1, .dir = PLAN_DIR_BOTH, .type = T1},
                                          {.from = 1, .to = 0},
                                          {.from = 0, .to = 2},
                                          {.from = 2, .to = 3, .dir = PLAN_DIR_OUT, .type = T2}}};
    /* Two state routes to one path: a T1 relationship takes either first move, then comes either of two moves without a
     * relationship. */
    out[6] = (struct automaton){.n_moves = 3,
                                .accepting = 1u << 1,
                                .moves = {{.from = 0, .to = 1, .dir = PLAN_DIR_OUT, .type = T1},
                                          {.from = 0, .to = 1, .dir = PLAN_DIR_OUT},
                                          {.from = 1, .to = 1, .dir = PLAN_DIR_BOTH}}};
    out[7] = (struct automaton){.n_moves = 5,
                                .accepting = 1u << 3,
                                .moves = {{.from = 0, .to = 1},
                                          {.from = 0, .to = 2},
                                          {.from = 1, .to = 3, .dir = PLAN_DIR_BOTH, .type = T1},
                                          {.from = 2, .to = 3, .dir = PLAN_DIR_BOTH},
                                          {.from = 3, .to = 3, .dir = PLAN_DIR_BOTH}}};
    return 8;
}

/* Every selector in selectors, every mode and every automaton, from every node of three random graphs, against brute
 * force. */
static void against_brute(int *failed, uint32_t n_selectors, const uint8_t *selectors)
{
    const uint64_t starts[] = {1, 2, 3, 4, 5, 6};
    const uint32_t horizon = 6;
    const uint8_t modes[] = {PLAN_PATH_WALK, PLAN_PATH_TRAIL, PLAN_PATH_ACYCLIC, PLAN_PATH_SIMPLE};
    for (uint64_t seed = 1; seed <= 3; seed++) {
        random_graph(seed * 7919);
        CN_CHECK(exec_test_open(&fixture) == CN_OK);
        fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
        static struct automaton list[8];
        uint32_t n_automata = automata(list);
        for (uint32_t ai = 0; ai < n_automata; ai++)
            for (uint32_t mi = 0; mi < 4; mi++)
                for (uint32_t si = 0; si < n_selectors; si++) {
                    uint8_t mode = modes[mi], selector = selectors[si];
                    // The two-route automata walk many state sequences per path, so one graph covers them.
                    if (ai >= 6 && seed > 1) continue;
                    bool finite = ai < 2 || mode != PLAN_PATH_WALK;
                    if (!finite && selector == PLAN_SELECT_ALL) continue;
                    uint64_t kth = selector == PLAN_SELECT_SHORTEST_K ? 3 : 2;
                    oracle(6, starts, &list[ai], mode, finite ? HOPS_MAX : horizon);
                    cn_status status = run(search(6, starts, &list[ai], mode, selector, kth), 40, true);
                    bool ok = status == CN_OK && selected(selector, kth, finite ? UINT32_MAX : horizon);
                    if (!ok)
                        printf("  seed %llu automaton %u mode %u selector %u status %d\n", (unsigned long long)seed, ai,
                               mode, selector, (int)status);
                    CN_CHECK(ok);
                }
        CN_CHECK(exec_test_close(&fixture));
    }
}

/* 1 -T1-> 2 twice, a self-loop on 2, 2 -T1-> 3. */
static void parallel_and_loops(int *failed)
{
    graph_reset(3);
    rel(1, T1, 2);
    rel(1, T1, 2);
    rel(2, T1, 2);
    rel(2, T1, 3);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton out = loop(1, PLAN_DIR_OUT, T1), both = loop(1, PLAN_DIR_BOTH, T1);
    CN_CHECK(rows_are(search(1, (const uint64_t[]){1}, &out, PLAN_PATH_TRAIL, PLAN_SELECT_ALL, 0),
                      "n1,n2,1-500-2;n1,n2,1-500-2-502-2;n1,n2,1-501-2;n1,n2,1-501-2-502-2;n1,n3,1-500-2-502-2-503-3;"
                      "n1,n3,1-500-2-503-3;n1,n3,1-501-2-502-2-503-3;n1,n3,1-501-2-503-3;"));
    /* Closed trails: the undirected self-loop counts once. */
    CN_CHECK(rows_are(search_to(2, 2, &both, PLAN_PATH_TRAIL, PLAN_SELECT_ALL, 0, 0),
                      "n2,n2,2-500-1-501-2;n2,n2,2-500-1-501-2-502-2;n2,n2,2-501-1-500-2;n2,n2,2-501-1-500-2-502-2;"
                      "n2,n2,2-502-2;n2,n2,2-502-2-500-1-501-2;n2,n2,2-502-2-501-1-500-2;"));
    CN_CHECK(rows_are(search_to(2, 2, &both, PLAN_PATH_TRAIL, PLAN_SELECT_ALL_SHORTEST, 0, 0), "n2,n2,2-502-2;"));
    CN_CHECK(rows_are(search_to(1, 1, &both, PLAN_PATH_SIMPLE, PLAN_SELECT_ALL, 0, 0),
                      "n1,n1,1-500-2-500-1;n1,n1,1-500-2-501-1;n1,n1,1-501-2-500-1;n1,n1,1-501-2-501-1;"));
    CN_CHECK(rows_are(search_to(1, 1, &both, PLAN_PATH_ACYCLIC, PLAN_SELECT_ALL, 0, 0), ""));

    /* r500 is bound earlier in the scope, so it is refused along the path. */
    const uint32_t tags[] = {NODE_TAGS, REL_TAGS, NODE_TAGS, PATH_TAGS};
    const plan_ref cells[] = {node_const(1), rel_const(0)};
    struct plan_path_search params = {.from_col = 0,
                                      .to_col = 2,
                                      .path_col = 3,
                                      .mode = PLAN_PATH_TRAIL,
                                      .selector = PLAN_SELECT_ALL,
                                      .bound_rels = ints(1, (const uint64_t[]){1})};
    CN_CHECK(rows_are(path_plan(1, 2, cells, tags, &out, params, 4, tags),
                      "n1,r500,n2,1-501-2;n1,r500,n2,1-501-2-502-2;n1,r500,n3,1-501-2-502-2-503-3;"
                      "n1,r500,n3,1-501-2-503-3;"));

    /* Bindings: the relationships as a list, the last node alone. */
    struct automaton bound = loop(1, PLAN_DIR_OUT, T1);
    for (uint32_t i = 0; i < bound.n_moves; i++) bound.moves[i].rel_bind = 1, bound.moves[i].node_bind = 2;
    const uint32_t btags[] = {NODE_TAGS, NODE_TAGS, LIST_TAGS, NODE_TAGS};
    struct plan_path_search bparams = {.from_col = 0,
                                       .to_col = 1,
                                       .path_col = PLAN_COL_NONE,
                                       .mode = PLAN_PATH_ACYCLIC,
                                       .selector = PLAN_SELECT_ALL,
                                       .bindings = ints(2, (const uint64_t[]){2, 3 | PLAN_PATH_BIND_ONE})};
    CN_CHECK(rows_are(path_plan(1, 1, (const plan_ref[]){node_const(1)}, btags, &bound, bparams, 4, btags),
                      "n1,n2,[r500],n2;n1,n2,[r501],n2;n1,n3,[r500|r503],n3;n1,n3,[r501|r503],n3;"));

    /* A row predicate over the target of the move and a move predicate over its relationship. */
    struct automaton filtered = loop(1, PLAN_DIR_OUT, T1);
    plan_ref not_three = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_NE, 0, 0, 2,
                                        exec_test_col(&fixture, PLAN_PATH_COL_TO), node_const(3));
    plan_ref not_501 =
        exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_NE, 0, 0, 2, exec_test_col(&fixture, 0), rel_const(1));
    for (uint32_t i = 0; i < filtered.n_moves; i++)
        filtered.moves[i].row_predicate = not_three, filtered.moves[i].predicate = not_501;
    CN_CHECK(rows_are(search(1, (const uint64_t[]){1}, &filtered, PLAN_PATH_WALK, PLAN_SELECT_ANY_K, 3),
                      "n1,n2,1-500-2;n1,n2,1-500-2-502-2;n1,n2,1-500-2-502-2-502-2;"));

    /* Two moves over the same relationship: one row when they bind alike, one per binding when they do not. */
    struct automaton twice = {.n_moves = 2,
                              .accepting = 1u << 1,
                              .moves = {{.from = 0, .to = 1, .dir = PLAN_DIR_OUT, .type = T1, .rel_bind = 1},
                                        {.from = 0, .to = 1, .dir = PLAN_DIR_OUT, .type = T1, .rel_bind = 1}}};
    const uint32_t ttags[] = {NODE_TAGS, NODE_TAGS, LIST_TAGS, LIST_TAGS};
    struct plan_path_search tparams = {.from_col = 0,
                                       .to_col = 1,
                                       .path_col = PLAN_COL_NONE,
                                       .mode = PLAN_PATH_WALK,
                                       .selector = PLAN_SELECT_ALL,
                                       .bindings = ints(2, (const uint64_t[]){2, 3})};
    plan_ref start = node_const(2);
    CN_CHECK(rows_are(path_plan(1, 1, &start, ttags, &twice, tparams, 4, ttags), "n2,n2,[r502],[];n2,n3,[r503],[];"));
    twice.moves[1].rel_bind = 2;
    CN_CHECK(rows_are(path_plan(1, 1, &start, ttags, &twice, tparams, 4, ttags),
                      "n2,n2,[],[r502];n2,n2,[r502],[];n2,n3,[],[r503];n2,n3,[r503],[];"));
    CN_CHECK(exec_test_close(&fixture));
}

/* Every match hash collides: only the kept keys tell matches apart, also across the growth of the set at 512 keys. */
static void colliding_keys(int *failed)
{
    enum : uint32_t { PARALLEL = 300 };
    graph_reset(2);
    for (uint32_t i = 0; i < PARALLEL; i++) rel(1, T1, 2);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    exec_path_key_mask = 0;
    struct automaton aut = {.n_moves = 3,
                            .accepting = 1u << 1,
                            .moves = {{.from = 0, .to = 1, .dir = PLAN_DIR_OUT, .type = T1, .rel_bind = 1},
                                      {.from = 0, .to = 1, .dir = PLAN_DIR_OUT, .type = T1, .rel_bind = 2},
                                      {.from = 0, .to = 1, .dir = PLAN_DIR_OUT, .type = T1, .rel_bind = 1}}};
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, LIST_TAGS, LIST_TAGS};
    struct plan_path_search params = {.from_col = 0,
                                      .to_col = 1,
                                      .path_col = PLAN_COL_NONE,
                                      .mode = PLAN_PATH_WALK,
                                      .selector = PLAN_SELECT_ALL,
                                      .bindings = ints(2, (const uint64_t[]){2, 3})};
    plan_ref start = node_const(1);
    // Parked after every turn too: the kept keys outlive the parks between full output batches.
    for (uint32_t round = 0; round < 2; round++) {
        parking = round == 1;
        CN_CHECK(run(path_plan(1, 1, &start, tags, &aut, params, 4, tags), 40, true) == CN_OK);
        CN_CHECK(res.n == 2 * PARALLEL && (!parking || parks > 1));
        for (uint32_t i = 1; i < res.n; i++) CN_CHECK(strcmp(res.text + res.at[i - 1], res.text + res.at[i]) != 0);
    }
    parking = false;
    CN_CHECK(exec_test_close(&fixture));

    /* The node taken once, or twice through a move without a relationship: two matches. */
    graph_reset(2);
    rel(1, T1, 2);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton again = {.n_moves = 3,
                              .accepting = 1u << 1,
                              .moves = {{.from = 0, .to = 1, .dir = PLAN_DIR_OUT, .type = T1, .node_bind = 1},
                                        {.from = 0, .to = 2, .dir = PLAN_DIR_OUT, .type = T1, .node_bind = 1},
                                        {.from = 2, .to = 1, .node_bind = 1}}};
    const uint32_t ntags[] = {NODE_TAGS, NODE_TAGS, LIST_TAGS};
    params.bindings = ints(1, (const uint64_t[]){2});
    start = node_const(1);
    CN_CHECK(rows_are(path_plan(1, 1, &start, ntags, &again, params, 3, ntags), "n1,n2,[n2];n1,n2,[n2|n2];"));
    exec_path_key_mask = UINT64_MAX;
    CN_CHECK(exec_test_close(&fixture));
}

/* Trail of 200 hops, path value large. */
static void long_trail(int *failed)
{
    graph_reset(201);
    for (uint64_t i = 1; i <= 200; i++) rel(i, T1, i + 1);
    rel(200, T1, 1);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton aut = loop(1, PLAN_DIR_BOTH, T1);
    CN_CHECK(run(search_to(1, 201, &aut, PLAN_PATH_TRAIL, PLAN_SELECT_ALL, 0, 0), 40, true) == CN_OK);
    CN_CHECK(res.n == 2);
    for (uint32_t i = 0; i < res.n; i++) {
        uint32_t hops = hops_of(res.text + res.at[i]);
        CN_CHECK(hops == 200 || hops == 2);
    }
    CN_CHECK(exec_test_close(&fixture));
}

/* A cycle of 70 nodes, walked both ways or around: paths past 64 relationships, where membership comes from the
 * per-path sets. */
static void long_cycle(int *failed)
{
    enum : uint32_t { CYCLE = 70 };
    graph_reset(CYCLE + 1);
    for (uint64_t i = 1; i <= CYCLE; i++) rel(i, T1, i % CYCLE + 1);
    rel(1, T1, CYCLE + 1); /* a leaf off the start: nothing may follow a SIMPLE path's return to it */
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton both = loop(1, PLAN_DIR_BOTH, T1), out = loop(1, PLAN_DIR_OUT, T1);
    const struct {
        uint8_t mode, selector;
        bool closed;
        uint32_t rows;
    } cases[] = {
        {PLAN_PATH_ACYCLIC, PLAN_SELECT_ALL, false, 2 * (CYCLE - 1) + 1},
        {PLAN_PATH_SIMPLE, PLAN_SELECT_ALL, false, 2 * CYCLE + 4}, /* also 1-2-1, 1-70-1, 1-71 and 1-71-1 */
        {PLAN_PATH_TRAIL, PLAN_SELECT_ALL, false, 2 * CYCLE + 3},  /* 1-71, or after the whole cycle */
        {PLAN_PATH_ACYCLIC, PLAN_SELECT_ALL_SHORTEST, true, 0},
        {PLAN_PATH_SIMPLE, PLAN_SELECT_ALL_SHORTEST, true, 1},
        {PLAN_PATH_TRAIL, PLAN_SELECT_ALL_SHORTEST, true, 1},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        plan_ref root = cases[i].closed ? search_to(1, 1, &out, cases[i].mode, cases[i].selector, 0, 0)
                                        : search(1, (const uint64_t[]){1}, &both, cases[i].mode, cases[i].selector, 0);
        cn_status status = run(root, 40, true);
        if (status != CN_OK || res.n != cases[i].rows) printf("  case %u: status %d, %u rows\n", i, (int)status, res.n);
        CN_CHECK(status == CN_OK && res.n == cases[i].rows);
        for (uint32_t row = 0; row < res.n && cases[i].closed; row++)
            CN_CHECK(hops_of(res.text + res.at[row]) == CYCLE);
    }
    CN_CHECK(exec_test_close(&fixture));
    /* A line of 70 hops whose third is doubled. The two shortest trails share the first two relationships, which leave
     * the backward walk's set when it turns to the second branch. */
    graph_reset(CYCLE + 1);
    for (uint64_t i = 1; i <= CYCLE; i++) rel(i, T1, i + 1);
    rel(3, T1, 4);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    CN_CHECK(run(search_to(1, CYCLE + 1, &out, PLAN_PATH_TRAIL, PLAN_SELECT_ALL_SHORTEST, 0, 0), 40, true) == CN_OK);
    CN_CHECK(res.n == 2);
    CN_CHECK(exec_test_close(&fixture));
}

/* bads(list): how many of the listed nodes are 2 or 6, the nodes labelled Bad below. */
static cn_status fn_bads(struct exec_ctx *, const val_ref *args, uint32_t, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER};
    if (args[0].tag != FMT_TAG_LIST) return CN_OK;
    base_cursor cursor = {args[0].u.s.ptr, args[0].u.s.ptr + args[0].u.s.len};
    uint64_t count = 0, bytes = 0;
    if (!base_rd_leb128(&cursor, &count) || !base_rd_leb128(&cursor, &bytes)) return CN_ERR_ARGUMENT;
    for (uint64_t i = 0; i < count; i++) {
        val_ref item;
        if (!val_decode(&cursor, &item)) return CN_ERR_ARGUMENT;
        uint64_t id = exec_u64_at(item.u.raw, 1);
        out->u.i += id == 2 || id == 6;
    }
    return CN_OK;
}

static plan_ref bads_is(uint8_t cmp, int64_t n)
{
    const struct func_entry bads = {.name = "bads",
                                    .impl = (const void *)(uintptr_t)fn_bads,
                                    .name_len = 4,
                                    .langs = 1u << 1,
                                    .arg_types = {LIST_TAGS},
                                    .result_types = 1u << FMT_TAG_INTEGER,
                                    .argc_min = 1,
                                    .argc_max = 1,
                                    .kind = FUNC_SCALAR,
                                    .flags = FUNC_DETERMINISTIC};
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    const struct func_entry *entry = nullptr;
    if (exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"bads", 4}, 1, &entry) != CN_OK) {
        if (exec_func_register(funcs, &bads) != CN_OK ||
            exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"bads", 4}, 1, &entry) != CN_OK)
            return 0;
    }
    plan_ref call =
        exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, exec_func_id(funcs, entry), 0, 1, exec_test_col(&fixture, 3));
    return exec_test_expr(&fixture, PLAN_EXPR_COMPARE, cmp, 0, 0, 2, call, exec_test_int(&fixture, n));
}

/* s=1 b1=2 v=3 a=4 c=5 b2=6 t=7: s -> b1 -> v, s -> a -> c -> v, v -> b2 -> t, every node taken into column 3. */
static plan_ref bad_search(uint8_t mode, plan_ref predicate)
{
    struct automaton aut = loop(1, PLAN_DIR_OUT, 0);
    for (uint32_t i = 0; i < aut.n_moves; i++) aut.moves[i].node_bind = 1;
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, PATH_TAGS, LIST_TAGS};
    const plan_ref cells[] = {node_const(1), node_const(7)};
    struct plan_path_search params = {.from_col = 0,
                                      .to_col = 1,
                                      .path_col = 2,
                                      .mode = mode,
                                      .selector = PLAN_SELECT_ANY_SHORTEST,
                                      .flags = PLAN_PARAM_TO_BOUND,
                                      .bindings = ints(1, (const uint64_t[]){3}),
                                      .predicate = predicate};
    return path_plan(1, 2, cells, tags, &aut, params, 4, tags);
}

static void selector_cases(int *failed)
{
    /* SHORTEST 2 GROUP: the direct relationship, then two hops through a or through t again. */
    graph_reset(3);
    rel(1, T1, 2);
    rel(1, T1, 3);
    rel(3, T1, 2);
    rel(2, T1, 2);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton out = loop(1, PLAN_DIR_OUT, 0);
    for (uint8_t mode = PLAN_PATH_WALK; mode <= PLAN_PATH_TRAIL; mode++)
        CN_CHECK(rows_are(search_to(1, 2, &out, mode, PLAN_SELECT_SHORTEST_K_GROUP, 2, 0),
                          "n1,n2,1-500-2;n1,n2,1-500-2-503-2;n1,n2,1-501-3-502-2;"));
    CN_CHECK(exec_test_close(&fixture));

    /* A trail with a mandatory T2 suffix: the shorter prefix to u takes the relationship of the suffix, the longer one
     * does not. s=1 t=2 u=3 x=4 y=5. */
    graph_reset(5);
    rel(1, T1, 2);
    rel(3, T2, 2);
    rel(1, T1, 4);
    rel(4, T1, 5);
    rel(5, T1, 3);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton suffix = {
        .n_moves = 2,
        .accepting = 1u << 1,
        .moves = {{.from = 0, .to = 0, .dir = PLAN_DIR_BOTH}, {.from = 0, .to = 1, .dir = PLAN_DIR_OUT, .type = T2}}};
    CN_CHECK(rows_are(search_to(1, 2, &suffix, PLAN_PATH_TRAIL, PLAN_SELECT_ANY_SHORTEST, 0, 0),
                      "n1,n2,1-502-4-503-5-504-3-501-2;"));
    CN_CHECK(rows_are(search_to(1, 2, &suffix, PLAN_PATH_WALK, PLAN_SELECT_ANY_SHORTEST, 0, 0),
                      "n1,n2,1-500-2-501-3-501-2;"));
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS};
    struct plan_path_search exists = {.from_col = 0,
                                      .to_col = 1,
                                      .path_col = PLAN_COL_NONE,
                                      .mode = PLAN_PATH_TRAIL,
                                      .selector = PLAN_SELECT_REACHABLE,
                                      .flags = PLAN_PARAM_TO_BOUND};
    CN_CHECK(rows_are(path_plan(1, 2, (const plan_ref[]){node_const(1), node_const(2)}, tags, &suffix, exists, 2, tags),
                      "n1,n2;"));
    CN_CHECK(exec_test_close(&fixture));

    /* At most one Bad node (monotone) and exactly one (not): the longer prefix s -> a -> c -> v wins. Exactly two takes
     * both Bad nodes. */
    graph_reset(7);
    rel(1, T1, 2);
    rel(2, T1, 3);
    rel(1, T1, 4);
    rel(4, T1, 5);
    rel(5, T1, 3);
    rel(3, T1, 6);
    rel(6, T1, 7);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    for (uint8_t mode = PLAN_PATH_WALK; mode <= PLAN_PATH_TRAIL; mode++) {
        CN_CHECK(rows_are(bad_search(mode, bads_is(PLAN_CMP_LE, 1)),
                          "n1,n7,1-502-4-503-5-504-3-505-6-506-7,[n4|n5|n3|n6|n7];"));
        CN_CHECK(rows_are(bad_search(mode, bads_is(PLAN_CMP_EQ, 1)),
                          "n1,n7,1-502-4-503-5-504-3-505-6-506-7,[n4|n5|n3|n6|n7];"));
        CN_CHECK(rows_are(bad_search(mode, bads_is(PLAN_CMP_EQ, 2)), "n1,n7,1-500-2-501-3-505-6-506-7,[n2|n3|n6|n7];"));
    }
    CN_CHECK(exec_test_close(&fixture));
}

static const uint8_t all_only[] = {PLAN_SELECT_ALL};
static const uint8_t every_selector[] = {PLAN_SELECT_ANY_K,      PLAN_SELECT_ANY_SHORTEST,     PLAN_SELECT_ALL_SHORTEST,
                                         PLAN_SELECT_SHORTEST_K, PLAN_SELECT_SHORTEST_K_GROUP, PLAN_SELECT_REACHABLE};

static void modes_body(void *, uint32_t, int *failed)
{
    parallel_and_loops(failed);
    colliding_keys(failed);
    long_trail(failed);
    long_cycle(failed);
    against_brute(failed, 1, all_only);
}

/* The rows in order, with ties among equal lengths, are the same at every grant, with memory held or not. */
static void same_order(int *failed)
{
    static char first[1u << 16];
    size_t first_len = 0;
    const uint64_t starts[] = {1, 2, 3, 4, 5, 6};
    random_graph(5ull * 7919);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton any = loop(1, PLAN_DIR_BOTH, 0);
    const uint8_t modes[] = {PLAN_PATH_WALK, PLAN_PATH_TRAIL};
    for (uint32_t mi = 0; mi < 2; mi++)
        for (uint32_t si = 0; si < sizeof every_selector; si++) {
            plan_ref root = search(6, starts, &any, modes[mi], every_selector[si], 3);
            mem_slab held[TMP_TEST_SLABS];
            uint32_t n_held = 0;
            // Round 3 parks after every turn.
            for (uint32_t round = 0; round < 4; round++) {
                parking = round == 3;
                if (round == 2)
                    while (n_held < TMP_TEST_SLABS - 20 &&
                           mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &held[n_held]) == CN_OK)
                        n_held++;
                CN_CHECK(run(root, round == 0 ? 40 : 16, false) == CN_OK);
                CN_CHECK(!parking || parks > 0);
                CN_CHECK(res.len <= sizeof first);
                if (round == 0) {
                    memcpy(first, res.text, res.len);
                    first_len = res.len;
                } else {
                    CN_CHECK(res.len == first_len && memcmp(first, res.text, res.len) == 0);
                }
            }
            while (n_held > 0) mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, held[--n_held]);
        }
    parking = false;
    CN_CHECK(exec_test_close(&fixture));
}

static void selectors_body(void *, uint32_t, int *failed)
{
    selector_cases(failed);
    for (end_out = 0; end_out <= 2; end_out += 2) {
        same_order(failed);
        against_brute(failed, sizeof every_selector, every_selector);
    }
    end_out = 0;
}

/* Parked after every turn, with each reload refused in turn: the same rows. */
static void refused_body(void *, uint32_t, int *failed)
{
    static char kept[1u << 16];
    uint64_t starts[64]; /* more rows than a batch holds */
    for (uint32_t i = 0; i < 64; i++) starts[i] = 1 + i % 6;
    random_graph(5ull * 7919);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton moves = loop(1, PLAN_DIR_BOTH, 0);
    for (uint32_t i = 0; i < moves.n_moves; i++)
        moves.moves[i].predicate =
            exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_NE, 0, 0, 2, exec_test_col(&fixture, 0), rel_const(1));
    parking = true;
    for (end_out = 0; end_out <= 2; end_out += 2) {
        plan_ref root = search(64, starts, &moves, PLAN_PATH_TRAIL,
                               end_out == 0 ? PLAN_SELECT_SHORTEST_K : PLAN_SELECT_ALL_SHORTEST, 3);
        CN_CHECK(run(root, 40, false) == CN_OK && parks > 1 && res.len <= sizeof kept);
        const size_t len = res.len;
        memcpy(kept, res.text, len);
        for (uint32_t at = 0; exec_refuse_next(REFUSE_PATH, &at, UINT32_MAX);) {
            cn_status status = run(root, 40, false);
            // A statement refused at its open ends there.
            CN_CHECK(status == CN_ERR_NO_FRAME ||
                     (status == CN_OK && res.len == len && memcmp(kept, res.text, len) == 0));
        }
    }
    end_out = 0;
    parking = false;
    CN_CHECK(exec_test_close(&fixture));
}

/* shortestPath *2..6 in TRAIL mode through a cluster of 60 nodes of out-degree 50: the walk search answers. Then a
 * closed pair whose shortest walks all take the only relationship of 1 twice falls back to trails, as brute force
 * says. */
static void trail_bfs_body(void *, uint32_t, int *failed)
{
    graph_reset(64);
    for (uint64_t src = 1; src <= 60; src++)
        for (uint64_t di = 1; di <= 50; di++) rel(src, T1, 1 + (src + di * 7) % 60);
    rel(60, T2, 61);
    rel(61, T2, 62);
    rel(62, T2, 63);
    rel(63, T2, 64);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton aut = chain(2, 6, PLAN_DIR_OUT, 0);
    const uint32_t before = store_dbl.iter_ranges;
    CN_CHECK(run(search_to(1, 64, &aut, PLAN_PATH_TRAIL, PLAN_SELECT_ANY_SHORTEST, 0, 0), 40, true) == CN_OK);
    CN_CHECK(res.n == 1 && hops_of(res.text + res.at[0]) == 5);
    CN_CHECK(store_dbl.iter_ranges - before < 60);
    CN_CHECK(run(search_to(1, 64, &aut, PLAN_PATH_TRAIL, PLAN_SELECT_ALL_SHORTEST, 0, 0), 40, true) == CN_OK);
    CN_CHECK(res.n >= 1);
    CN_CHECK(exec_test_close(&fixture));

    graph_reset(4);
    rel(1, T1, 2);
    rel(2, T1, 3);
    rel(3, T1, 4);
    rel(4, T1, 2);
    rel(1, T1, 4);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton both = chain(2, 6, PLAN_DIR_BOTH, 0);
    const uint8_t selectors[] = {PLAN_SELECT_ANY_SHORTEST, PLAN_SELECT_ALL_SHORTEST, PLAN_SELECT_REACHABLE};
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(run(search_to(1, 1, &both, PLAN_PATH_TRAIL, selectors[i], 0, 0), 40, true) == CN_OK);
        oracle(1, (const uint64_t[]){1}, &both, PLAN_PATH_TRAIL, HOPS_MAX);
        /* The oracle runs to every end, so keep only the group of 1. */
        uint32_t n = 0;
        for (uint32_t j = 0; j < want.n; j++)
            if (strncmp(want.text + want.at[j], "n1,n1,", 6) == 0) {
                want.at[n] = want.at[j];
                want.hops[n++] = want.hops[j];
            }
        want.n = n;
        uint32_t shortest = UINT32_MAX;
        for (uint32_t j = 0; j < want.n; j++) shortest = want.hops[j] < shortest ? want.hops[j] : shortest;
        CN_CHECK(shortest == 3 && selected(selectors[i], 1, UINT32_MAX));
    }
    CN_CHECK(rows_are(search_to(1, 1, &both, PLAN_PATH_TRAIL, PLAN_SELECT_ALL_SHORTEST, 0, 0),
                      "n1,n1,1-500-2-503-4-504-1;n1,n1,1-504-4-503-2-500-1;"));
    CN_CHECK(exec_test_close(&fixture));
}

/* A test of the end alone reads each node of a chain once, however far the end that passes. */
static void end_test_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { NODES = 300 };
    graph_reset(NODES);
    for (uint64_t src = 1; src < NODES; src++) rel(src, T1, src + 1);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton aut = loop(1, PLAN_DIR_OUT, T1);
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS};
    for (uint64_t end = 2; end <= NODES; end += NODES - 2) {
        const struct plan_path_search params = {.to_col = 1,
                                                .path_col = PLAN_COL_NONE,
                                                .mode = PLAN_PATH_TRAIL,
                                                .selector = PLAN_SELECT_ANY_SHORTEST,
                                                .end_predicate = true,
                                                .predicate =
                                                    exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2,
                                                                   exec_test_col(&fixture, 1), node_const(end))};
        const uint32_t before = store_dbl.iter_ranges;
        CN_CHECK(run(path_plan(1, 1, (const plan_ref[]){node_const(1)}, tags, &aut, params, 2, tags), 40, true) ==
                 CN_OK);
        CN_CHECK(res.n == 1 && strcmp(res.text, end == 2 ? "n1,n2" : "n1,n300") == 0);
        CN_CHECK(store_dbl.iter_ranges - before <= NODES);
    }
    CN_CHECK(exec_test_close(&fixture));
}

/* A chain of 2,000 hops while the account keeps only a few slabs free: the trail stack, the visited set, the
 * length-ordered search and the 114 KB path value all leave memory. */
static void spill_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { HOPS = 2000 };
    graph_reset(HOPS + 1);
    for (uint64_t i = 1; i <= HOPS; i++) rel(i, T1, i + 1);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct automaton aut = loop(1, PLAN_DIR_OUT, T1);
    plan_ref plans[3] = {search_to(1, HOPS + 1, &aut, PLAN_PATH_TRAIL, PLAN_SELECT_ALL, 0, 0),
                         search_to(1, HOPS + 1, &aut, PLAN_PATH_TRAIL, PLAN_SELECT_ANY_SHORTEST, 0,
                                   exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_TRUE})),
                         0};
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS};
    struct plan_path_search reach = {.from_col = 0,
                                     .to_col = 1,
                                     .path_col = PLAN_COL_NONE,
                                     .mode = PLAN_PATH_WALK,
                                     .selector = PLAN_SELECT_REACHABLE};
    plans[2] = path_plan(1, 1, (const plan_ref[]){node_const(1)}, tags, &aut, reach, 2, tags);
    mem_slab held[TMP_TEST_SLABS];
    uint32_t n_held = 0;
    while (n_held < TMP_TEST_SLABS &&
           mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &held[n_held]) == CN_OK)
        n_held++;
    for (uint32_t i = 0; i < 20 && n_held > 0; i++)
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, held[--n_held]);
    for (uint32_t i = 0; i < 2; i++) {
        CN_CHECK(run(plans[i], 16, false) == CN_OK);
        CN_CHECK(res.n == 1 && hops_of(res.text + res.at[0]) == HOPS);
    }
    CN_CHECK(run(plans[2], 16, false) == CN_OK);
    CN_CHECK(res.n == HOPS);
    while (n_held > 0) mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, held[--n_held]);
    CN_CHECK(exec_test_close(&fixture));
}

/* What quad_search plans past its defaults (out, WALK, REACHABLE, no path). With a path, the shortest. */
static struct quad_opts {
    uint8_t dir, mode, selector;
    bool path;
} quad;

/* Terms a b c d p q g1 g2 are ids 1 to 8. */
static plan_ref quad_search(const char *start, plan_ref types, plan_ref graph_expr, uint32_t n_dataset,
                            const char *const *dataset)
{
    const uint32_t tags[] = {TERM_TAGS, TERM_TAGS, LIST_TAGS};
    uint32_t n_cols = quad.path ? 3 : 2;
    uint8_t dir = quad.dir == 0 ? PLAN_DIR_OUT : quad.dir;
    plan_ref names[4] = {0};
    for (uint32_t i = 0; i < n_dataset; i++) names[i] = exec_test_str(&fixture, dataset[i]);
    struct plan_path_search params = {.from_col = 0,
                                      .to_col = 1,
                                      .path_col = quad.path ? 2 : PLAN_COL_NONE,
                                      .mode = quad.mode == 0 ? PLAN_PATH_WALK : quad.mode,
                                      .selector = quad.selector != 0 ? quad.selector
                                                  : quad.path        ? PLAN_SELECT_ANY_SHORTEST
                                                                     : PLAN_SELECT_REACHABLE,
                                      .graph_expr = graph_expr,
                                      .dataset = n_dataset == 0 ? 0 : exec_test_list(&fixture, n_dataset, names)};
    plan_ref root = exec_test_values(&fixture, 1, 1, (const plan_ref[]){exec_test_str(&fixture, start)}, tags);
    plan_ref transition = exec_test_object(
        &fixture, &(struct plan_path_transition){.from_state = 0, .to_state = 1, .direction = dir, .types = types},
        sizeof(struct plan_path_transition));
    plan_ref again = exec_test_object(
        &fixture, &(struct plan_path_transition){.from_state = 1, .to_state = 1, .direction = dir, .types = types},
        sizeof(struct plan_path_transition));
    params.transitions = exec_test_list(&fixture, 2, (const plan_ref[]){transition, again});
    params.accepting = ints(1, (const uint64_t[]){1});
    params.graph = GRAPH;
    root = exec_test_node(&fixture, PLAN_OP_PATH_SEARCH, root, &params, sizeof params, n_cols, tags);
    return exec_test_result(&fixture, root, n_cols, tags);
}

/* Quads around a cycle of 70 terms and to a leaf off its start, whose quad shares (s, p) with the first quad of the
 * cycle: trails past 64 quads, with each quad told apart by all four ids. */
static void quad_cycle(int *failed)
{
    enum : uint32_t { CYCLE = 70 };
    char name[8];
    sd_reset();
    for (uint32_t i = 1; i <= CYCLE + 1; i++) {
        (void)snprintf(name, sizeof name, "t%u", i);
        sd_term_add(FMT_TAG_STRING, name);
    }
    sd_term_add(FMT_TAG_STRING, "p");
    for (uint64_t i = 1; i <= CYCLE; i++) sd_quad_add(GRAPH, i, CYCLE + 2, i % CYCLE + 1, 0);
    sd_quad_add(GRAPH, 1, CYCLE + 2, CYCLE + 1, 0);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    CN_CHECK(plan_sem_set(&fixture.arena, &(struct plan_sem){.cmp_mode = VAL_CMP_SPARQL_TERM}) == CN_OK);
    quad.dir = PLAN_DIR_BOTH, quad.mode = PLAN_PATH_TRAIL, quad.selector = PLAN_SELECT_ALL;
    CN_CHECK(run(quad_search("t1", exec_test_str(&fixture, "p"), 0, 0, nullptr), 40, true) == CN_OK);
    CN_CHECK(res.n == 2 * CYCLE + 3); /* t1-t71, or after the whole cycle */
    quad = (struct quad_opts){0};
    CN_CHECK(exec_test_close(&fixture));
}

static void quads_body(void *, uint32_t, int *failed)
{
    sd_reset();
    const char *names[] = {"a", "b", "c", "d", "p", "q", "g1", "g2"};
    for (uint32_t i = 0; i < 8; i++) sd_term_add(FMT_TAG_STRING, names[i]);
    sd_quad_add(GRAPH, 1, 5, 2, 0);
    sd_quad_add(GRAPH, 2, 5, 3, 0);
    sd_quad_add(GRAPH, 1, 5, 3, 7);
    sd_quad_add(GRAPH, 3, 5, 4, 7);
    sd_quad_add(GRAPH, 2, 6, 4, 0);
    sd_quad_add(GRAPH, 3, 5, 4, 8);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    CN_CHECK(plan_sem_set(&fixture.arena, &(struct plan_sem){.cmp_mode = VAL_CMP_SPARQL_TERM}) == CN_OK);
    plan_ref pred = exec_test_str(&fixture, "p");
    CN_CHECK(rows_are(quad_search("a", pred, 0, 0, nullptr), "a,b;a,c;"));
    CN_CHECK(rows_are(quad_search("a", 0, 0, 0, nullptr), "a,b;a,c;a,d;"));
    CN_CHECK(rows_are(quad_search("a", pred, exec_test_str(&fixture, "g1"), 0, nullptr), "a,c;a,d;"));
    CN_CHECK(rows_are(quad_search("a", pred, exec_test_str(&fixture, "zz"), 0, nullptr), ""));
    CN_CHECK(rows_are(quad_search("a", pred, exec_test_expr(&fixture, PLAN_EXPR_WILDCARD, 0, 0, 0, 0), 0, nullptr),
                      "a,c;a,d;"));
    CN_CHECK(rows_are(quad_search("a", pred, 0, 1, (const char *const[]){"g2"}), ""));
    CN_CHECK(rows_are(quad_search("c", pred, 0, 2, (const char *const[]){"g2", "zz"}), "c,d;"));
    plan_ref not_p =
        exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 1, pred));
    CN_CHECK(rows_are(quad_search("b", not_p, 0, 0, nullptr), "b,d;"));
    CN_CHECK(rows_are(quad_search("a", not_p, 0, 0, nullptr), ""));
    quad.path = true;
    CN_CHECK(rows_are(quad_search("a", pred, 0, 0, nullptr), "a,b,[a|[a|p|b|-]|b];a,c,[a|[a|p|b|-]|b|[b|p|c|-]|c];"));
    CN_CHECK(rows_are(quad_search("a", pred, exec_test_str(&fixture, "g1"), 0, nullptr),
                      "a,c,[a|[a|p|c|g1]|c];a,d,[a|[a|p|c|g1]|c|[c|p|d|g1]|d];"));
    quad.dir = PLAN_DIR_IN;
    CN_CHECK(rows_are(quad_search("c", pred, 0, 0, nullptr), "c,a,[c|[b|p|c|-]|b|[a|p|b|-]|a];c,b,[c|[b|p|c|-]|b];"));
    quad = (struct quad_opts){0};
    CN_CHECK(exec_test_close(&fixture));
    quad_cycle(failed);
}

static void run_test(buf_test_body *body, int *failed)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, body);
    exec_test_stop(&fixture);
    // The store double is shared by every test of the binary, and later ones expect it empty.
    sd_reset();
    CN_CHECK(ok);
}

CN_TEST(u_path_modes)
{
    run_test(modes_body, failed);
}

CN_TEST(u_path_selectors)
{
    run_test(selectors_body, failed);
}

CN_TEST(u_path_refused)
{
    run_test(refused_body, failed);
}

CN_TEST(u_path_end_test)
{
    run_test(end_test_body, failed);
}

CN_TEST(u_path_trail_shortest_bfs)
{
    run_test(trail_bfs_body, failed);
}

CN_TEST(s_path_spill)
{
    run_test(spill_body, failed);
}

CN_TEST(u_path_quads)
{
    run_test(quads_body, failed);
}
