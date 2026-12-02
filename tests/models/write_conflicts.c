/* Write-then-check conflicts between graph operations, and dictionary interning. */
#include <stdbool.h>
#include <stdint.h>

#define NTX  3u
#define NKEY 14u
#define MAXV 3u

enum : uint8_t { K_N1, K_N2, K_P1, K_E0, K_E1, K_UK, K_PAR, K_CH0, K_CH1, K_GR, K_Q0, K_Q1, K_X, K_DICT };
enum { PH_IDLE, PH_RUN, PH_COMMIT, PH_ABORT };
enum {
    OP_EDGE,
    OP_N1DEL,
    OP_N2DEL,
    OP_SETP,
    OP_LBLRM,
    OP_UKINS,
    OP_CHILD,
    OP_PDEL,
    OP_QINS,
    OP_GDROP,
    OP_INTERN,
    OP_X,
    OP_COUNT
};
enum {
    ST_WN1,
    ST_WN2,
    ST_WP1,
    ST_WUK,
    ST_WPAR,
    ST_WGR,
    ST_WX,
    ST_WDICT,
    ST_WEOWN,
    ST_WCHOWN,
    ST_WQOWN,
    ST_WQ0,
    ST_WQ1,
    ST_CHECK,
    ST_LOOKUP,
    ST_END
};
enum { ACT_BEGIN, ACT_STEP, ACT_COMMIT, ACT_ROLLBACK };
enum { CK_OK, CK_CONFLICT, CK_ABORT };

/* Node record: bit 0 alive, bit 1 carries the label the edge type requires. */
static const uint8_t base_value[NKEY] = {3, 1, 1, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0};

static const uint8_t program[OP_COUNT][5] = {
    [OP_EDGE] = {ST_WEOWN, ST_CHECK, ST_END},    [OP_N1DEL] = {ST_WN1, ST_WP1, ST_CHECK, ST_END},
    [OP_N2DEL] = {ST_WN2, ST_CHECK, ST_END},     [OP_SETP] = {ST_WP1, ST_WN1, ST_END},
    [OP_LBLRM] = {ST_WN1, ST_CHECK, ST_END},     [OP_UKINS] = {ST_WUK, ST_CHECK, ST_END},
    [OP_CHILD] = {ST_WCHOWN, ST_CHECK, ST_END},  [OP_PDEL] = {ST_WPAR, ST_CHECK, ST_END},
    [OP_QINS] = {ST_WQOWN, ST_CHECK, ST_END},    [OP_GDROP] = {ST_WGR, ST_WQ0, ST_WQ1, ST_CHECK, ST_END},
    [OP_INTERN] = {ST_LOOKUP, ST_WDICT, ST_END}, [OP_X] = {ST_WX, ST_END},
};

/* Pairs whose operations conflict in the conflict table, or share a key. Both orders apply. */
static const uint8_t conflict_pairs[][2] = {
    {OP_EDGE, OP_N1DEL},  {OP_EDGE, OP_N2DEL},  {OP_EDGE, OP_LBLRM},  {OP_N1DEL, OP_N1DEL},
    {OP_N1DEL, OP_SETP},  {OP_N1DEL, OP_LBLRM}, {OP_SETP, OP_SETP},   {OP_SETP, OP_LBLRM},
    {OP_LBLRM, OP_LBLRM}, {OP_N2DEL, OP_N2DEL}, {OP_UKINS, OP_UKINS}, {OP_CHILD, OP_PDEL},
    {OP_PDEL, OP_PDEL},   {OP_QINS, OP_GDROP},  {OP_GDROP, OP_GDROP}, {OP_INTERN, OP_INTERN},
};

static const char *const opname[OP_COUNT] = {
    "edge insert",  "node 1 delete", "node 2 delete", "set property", "label removal", "unique insert",
    "child insert", "parent delete", "quad insert",   "graph drop",   "intern",        "plain write",
};

static const char *const stepname[ST_END + 1] = {
    "write node 1",     "write node 2", "write property",    "write unique key",
    "write parent",     "write graph",  "write plain key",   "write dictionary entry",
    "write edge",       "write child",  "write quad",        "tombstone quad 0",
    "tombstone quad 1", "check",        "lookup dictionary", "end",
};

typedef struct {
    uint8_t phase[NTX], operation[NTX], program_step[NTX], snapshot[NTX], commit_seq[NTX], interned_id[NTX];
    uint8_t clock;
    uint8_t version_count[NKEY];
    uint8_t version_txn[NKEY][MAXV], version_value[NKEY][MAXV];
} model_state;

#define MODEL_NAME       "write_conflicts"
#define MODEL_MAX_ACTS   32
#define MODEL_MAX_STATES (1u << 20)
#include "state_search.h"

static bool conflicts(uint8_t first_op, uint8_t second_op)
{
    for (size_t i = 0; i < sizeof conflict_pairs / sizeof conflict_pairs[0]; i++) {
        if ((conflict_pairs[i][0] == first_op && conflict_pairs[i][1] == second_op) ||
            (conflict_pairs[i][0] == second_op && conflict_pairs[i][1] == first_op))
            return true;
    }
    return false;
}

/* The value transaction reader sees for key: its own version, or the newest version committed at or before its
 * snapshot. */
static uint8_t view(const model_state *state, uint8_t reader, uint8_t key)
{
    for (int i = state->version_count[key]; i > 0; i--) {
        uint8_t writer = state->version_txn[key][i - 1];
        if (writer == reader ||
            (state->phase[writer] == PH_COMMIT && state->commit_seq[writer] <= state->snapshot[reader]))
            return state->version_value[key][i - 1];
    }
    return base_value[key];
}

/* The newest committed value of key, whatever the snapshot: used by dictionary lookups and by the invariants. */
static uint8_t latest(const model_state *state, uint8_t key)
{
    uint8_t value = base_value[key], best_seq = 0;
    for (uint8_t i = 0; i < state->version_count[key]; i++) {
        uint8_t writer = state->version_txn[key][i];
        if (state->phase[writer] == PH_COMMIT && state->commit_seq[writer] > best_seq) {
            best_seq = state->commit_seq[writer];
            value = state->version_value[key][i];
        }
    }
    return value;
}

static uint8_t count_present(const model_state *state, uint8_t key)
{
    uint8_t n = (uint8_t)(base_value[key] != 0);
    for (uint8_t i = 0; i < state->version_count[key]; i++) {
        if (state->phase[state->version_txn[key][i]] == PH_COMMIT && state->version_value[key][i] != 0) n++;
    }
    return n;
}

/* A version of another transaction that txn's write or check must respect: still running, or committed after txn's
 * snapshot. */
static bool blocks(const model_state *state, uint8_t txn, uint8_t writer)
{
    return writer != txn && (state->phase[writer] == PH_RUN ||
                             (state->phase[writer] == PH_COMMIT && state->commit_seq[writer] > state->snapshot[txn]));
}

static bool same_key_block(const model_state *state, uint8_t txn, uint8_t key, uint8_t *who)
{
    if (state->version_count[key] == 0) return false;
    uint8_t writer = state->version_txn[key][state->version_count[key] - 1];
    *who = writer;
    return blocks(state, txn, writer);
}

static bool other_live(const model_state *state, uint8_t txn, uint8_t key, uint8_t *who)
{
    for (uint8_t i = 0; i < state->version_count[key]; i++) {
        if (blocks(state, txn, state->version_txn[key][i])) {
            *who = state->version_txn[key][i];
            return true;
        }
    }
    return false;
}

/* A node version that deletes the node or drops the label the edge type requires. A property-only version is not one.
 */
static bool endpoint_broken(uint8_t key, uint8_t value)
{
    return key == K_N1 ? (value & 3u) != 3u : (value & 1u) == 0;
}

static bool other_breaking(const model_state *state, uint8_t txn, uint8_t key, uint8_t *who)
{
    for (uint8_t i = 0; i < state->version_count[key]; i++) {
        if (blocks(state, txn, state->version_txn[key][i]) && endpoint_broken(key, state->version_value[key][i])) {
            *who = state->version_txn[key][i];
            return true;
        }
    }
    return false;
}

static bool edge_visible(const model_state *state, uint8_t txn)
{
    return view(state, txn, K_E0) == 1 || view(state, txn, K_E1) == 1;
}

static bool pre_ok(const model_state *state, uint8_t txn, uint8_t operation)
{
    switch (operation) {
    case OP_EDGE: return (view(state, txn, K_N1) & 3) == 3 && (view(state, txn, K_N2) & 1) != 0;
    case OP_N1DEL: return (view(state, txn, K_N1) & 1) != 0;
    case OP_N2DEL: return (view(state, txn, K_N2) & 1) != 0;
    case OP_SETP: return (view(state, txn, K_N1) & 1) != 0 && view(state, txn, K_P1) == 1;
    case OP_LBLRM: return (view(state, txn, K_N1) & 3) == 3;
    case OP_CHILD:
    case OP_PDEL: return view(state, txn, K_PAR) == 1;
    case OP_QINS:
    case OP_GDROP: return view(state, txn, K_GR) == 1;
    default: return true;
    }
}

static uint8_t value_for(const model_state *state, uint8_t txn, uint8_t operation, uint8_t key)
{
    switch (operation) {
    case OP_SETP: return view(state, txn, key);
    case OP_LBLRM: return (uint8_t)(view(state, txn, K_N1) & 1u);
    case OP_INTERN: return (uint8_t)(txn + 1u);
    case OP_N1DEL:
    case OP_N2DEL:
    case OP_PDEL:
    case OP_GDROP: return 0;
    default: return 1;
    }
}

static uint8_t key_of(uint8_t code, uint8_t txn)
{
    switch (code) {
    case ST_WN1: return K_N1;
    case ST_WN2: return K_N2;
    case ST_WP1: return K_P1;
    case ST_WUK: return K_UK;
    case ST_WPAR: return K_PAR;
    case ST_WGR: return K_GR;
    case ST_WX: return K_X;
    case ST_WDICT: return K_DICT;
    case ST_WQ0: return K_Q0;
    case ST_WQ1: return K_Q1;
    case ST_WEOWN: return (uint8_t)(txn == 0 ? K_E0 : K_E1);
    case ST_WCHOWN: return (uint8_t)(txn == 0 ? K_CH0 : K_CH1);
    default: return (uint8_t)(txn == 0 ? K_Q0 : K_Q1);
    }
}

static uint8_t end_position(uint8_t operation)
{
    uint8_t position = 0;
    while (program[operation][position] != ST_END) position++;
    return position;
}

/* The checks run after the writes of the operation, so each side writes before it reads the other. */
static int check(const model_state *state, uint8_t txn, uint8_t operation, uint8_t *who)
{
    switch (operation) {
    case OP_EDGE:
        if (other_breaking(state, txn, K_N1, who) || other_breaking(state, txn, K_N2, who)) return CK_CONFLICT;
        return CK_OK;
    case OP_N1DEL:
    case OP_N2DEL:
    case OP_LBLRM:
        if (edge_visible(state, txn)) return CK_ABORT;
#if CN_MODEL_BROKEN
        /* broken: a node delete skips its KS_OUT/KS_IN check, so a concurrent relationship can commit to a deleted end
         * node */
        if (operation != OP_LBLRM) return CK_OK;
#endif
        if (other_live(state, txn, K_E0, who) || other_live(state, txn, K_E1, who)) return CK_CONFLICT;
        return CK_OK;
    case OP_UKINS:
        /* A value held by a committed, undeleted element is a duplicate whatever the snapshot. */
        if (latest(state, K_UK) == 1) return CK_ABORT;
        if (other_live(state, txn, K_UK, who)) return CK_CONFLICT;
        return CK_OK;
    case OP_CHILD:
        if (other_live(state, txn, K_PAR, who)) return CK_CONFLICT;
        return CK_OK;
    case OP_PDEL:
        if (view(state, txn, K_CH0) == 1 || view(state, txn, K_CH1) == 1) return CK_ABORT;
        if (other_live(state, txn, K_CH0, who) || other_live(state, txn, K_CH1, who)) return CK_CONFLICT;
        return CK_OK;
    case OP_QINS:
        if (other_live(state, txn, K_GR, who)) return CK_CONFLICT;
        return CK_OK;
    case OP_GDROP:
        if (other_live(state, txn, K_Q0, who) || other_live(state, txn, K_Q1, who)) return CK_CONFLICT;
        return CK_OK;
    default: return CK_OK;
    }
}

static bool install(model_state *state, uint8_t txn, uint8_t key, uint8_t value)
{
    uint8_t count = state->version_count[key];
    if (count == MAXV) return false;
    state->version_txn[key][count] = txn;
    state->version_value[key][count] = value;
    state->version_count[key] = (uint8_t)(count + 1u);
    return true;
}

/* Rollback removes the transaction's versions, so an aborted version never affects a later check. */
static void abort_txn(model_state *state, uint8_t txn)
{
    state->phase[txn] = PH_ABORT;
    for (uint8_t key = 0; key < NKEY; key++) {
        uint8_t kept = 0;
        for (uint8_t i = 0; i < state->version_count[key]; i++) {
            if (state->version_txn[key][i] != txn) {
                state->version_txn[key][kept] = state->version_txn[key][i];
                state->version_value[key][kept] = state->version_value[key][i];
                kept++;
            }
        }
        for (uint8_t i = kept; i < state->version_count[key]; i++) {
            state->version_txn[key][i] = 0;
            state->version_value[key][i] = 0;
        }
        state->version_count[key] = kept;
    }
}

/* A conflict is legal only between operations the table names; anything else is a false conflict. */
static const char *conflict_result(const model_state *state, uint8_t txn, uint8_t who)
{
    if (conflicts(state->operation[txn], state->operation[who])) return NULL;
    return "conflict between operations the conflict table does not relate";
}

static uint32_t encode(uint8_t kind, uint8_t txn, uint8_t arg)
{
    return (uint32_t)kind << 16 | (uint32_t)txn << 8 | arg;
}

static int model_acts(const model_state *state, uint32_t *out)
{
    int n = 0;
    for (uint8_t txn = 0; txn < NTX; txn++) {
        if (state->phase[txn] == PH_IDLE) {
            uint8_t first = txn < 2 ? 0 : OP_X;
            uint8_t last = txn < 2 ? OP_INTERN : OP_X;
            for (uint8_t operation = first; operation <= last; operation++)
                out[n++] = encode(ACT_BEGIN, txn, operation);
        } else if (state->phase[txn] == PH_RUN) {
            uint8_t code = program[state->operation[txn]][state->program_step[txn]];
            out[n++] = code == ST_END ? encode(ACT_COMMIT, txn, 0) : encode(ACT_STEP, txn, code);
            if (txn < 2) out[n++] = encode(ACT_ROLLBACK, txn, 0);
        }
    }
    return n;
}

static const char *model_apply(const model_state *before, uint32_t action, model_state *after)
{
    uint8_t kind = (uint8_t)(action >> 16), txn = (uint8_t)(action >> 8), arg = (uint8_t)action;
    *after = *before;
    if (kind == ACT_BEGIN) {
        after->phase[txn] = PH_RUN;
        after->operation[txn] = arg;
        after->program_step[txn] = 0;
        after->snapshot[txn] = before->clock;
        return NULL;
    }
    if (kind == ACT_COMMIT) {
        after->clock++;
        after->phase[txn] = PH_COMMIT;
        after->commit_seq[txn] = after->clock;
        return NULL;
    }
    if (kind == ACT_ROLLBACK) {
        abort_txn(after, txn);
        return NULL;
    }

    uint8_t operation = before->operation[txn];
    uint8_t code = program[operation][before->program_step[txn]];
    if (code == ST_LOOKUP) {
        uint8_t value = latest(before, K_DICT);
        if (value != 0) {
            after->interned_id[txn] = value;
            after->program_step[txn] = end_position(operation);
        } else {
            after->program_step[txn]++;
        }
        return NULL;
    }
    if (code == ST_CHECK) {
        uint8_t who = 0;
        int result = check(before, txn, operation, &who);
        if (result == CK_OK) {
            after->program_step[txn]++;
        } else if (result == CK_ABORT) {
            abort_txn(after, txn);
        } else {
            const char *error = conflict_result(before, txn, who);
            if (error != NULL) return error;
            abort_txn(after, txn);
        }
        return NULL;
    }

    if (before->program_step[txn] == 0 && !pre_ok(before, txn, operation)) {
        abort_txn(after, txn);
        return NULL;
    }
    uint8_t key = key_of(code, txn);
    uint8_t who = 0;
    if (same_key_block(before, txn, key, &who)) {
        const char *error = conflict_result(before, txn, who);
        if (error != NULL) return error;
        if (operation == OP_INTERN) {
            /* Dictionary interning retries from the lookup with a new snapshot, as a system transaction does. */
            after->program_step[txn] = 0;
            after->snapshot[txn] = before->clock;
            return NULL;
        }
        abort_txn(after, txn);
        return NULL;
    }
    uint8_t value = value_for(before, txn, operation, key);
    if (!install(after, txn, key, value)) return "a key needs more version slots than the model holds";
    if (operation == OP_INTERN) after->interned_id[txn] = value;
    after->program_step[txn]++;
    return NULL;
}

static bool wrote(const model_state *state, uint8_t txn)
{
    for (uint8_t key = 0; key < NKEY; key++) {
        for (uint8_t i = 0; i < state->version_count[key]; i++) {
            if (state->version_txn[key][i] == txn) return true;
        }
    }
    return false;
}

static const char *invariants(const model_state *state)
{
    if (state->phase[2] == PH_ABORT) return "non-conflicting writer was aborted";

    for (uint8_t txn_a = 0; txn_a < NTX; txn_a++) {
        for (uint8_t txn_b = 0; txn_b < NTX; txn_b++) {
            if (txn_a == txn_b || state->phase[txn_a] != PH_COMMIT || state->phase[txn_b] != PH_COMMIT ||
                state->commit_seq[txn_a] >= state->commit_seq[txn_b])
                continue;
            if (state->snapshot[txn_b] < state->commit_seq[txn_a] && wrote(state, txn_a) && wrote(state, txn_b) &&
                conflicts(state->operation[txn_a], state->operation[txn_b]))
                return "two conflicting transactions both committed";
        }
    }

    uint8_t node1 = latest(state, K_N1), node2 = latest(state, K_N2), prop1 = latest(state, K_P1);
    uint8_t parent = latest(state, K_PAR), graph = latest(state, K_GR);
    for (uint8_t key = K_E0; key <= K_E1; key++) {
        if (latest(state, key) == 1 && !((node1 & 3) == 3 && (node2 & 1) != 0))
            return "relationship committed without its end nodes or their label";
    }
    if (prop1 == 1 && (node1 & 1) == 0) return "property committed on a missing node";
    for (uint8_t key = K_CH0; key <= K_CH1; key++) {
        if (latest(state, key) == 1 && parent != 1) return "child committed without its parent";
    }
    for (uint8_t key = K_Q0; key <= K_Q1; key++) {
        if (latest(state, key) == 1 && graph != 1) return "quad committed into a dropped graph";
    }
    if (count_present(state, K_UK) > 1) return "two live elements hold one unique key value";
    if (count_present(state, K_DICT) > 1) return "one dictionary entry committed with two ids";
    for (uint8_t txn = 0; txn < NTX; txn++) {
        if (state->phase[txn] == PH_COMMIT && state->operation[txn] == OP_INTERN &&
            state->interned_id[txn] != latest(state, K_DICT))
            return "a committed transaction holds an id other than the entry's";
    }
    return NULL;
}

static const char *model_check(const model_state *state, const uint32_t *acts, int n)
{
    (void)acts;
    if (n == 0 && state->phase[2] != PH_COMMIT) return "search ended with the non-conflicting writer not committed";
    return invariants(state);
}

static void model_print(const model_state *before, uint32_t action)
{
    (void)before;
    uint8_t kind = (uint8_t)(action >> 16), txn = (uint8_t)(action >> 8), arg = (uint8_t)action;
    switch (kind) {
    case ACT_BEGIN: printf("T%u begin %s", txn, opname[arg]); break;
    case ACT_STEP: printf("T%u %s", txn, stepname[arg]); break;
    case ACT_COMMIT: printf("T%u commit", txn); break;
    default: printf("T%u rollback", txn); break;
    }
}

int main(void)
{
    model_state init = {0};
    uint32_t n = 0;
    int result = search_run(&init, &n);
    if (result == 0) printf("write_conflicts: %u states explored, no violation\n", n);
    return result;
}
