/* Write-then-check conflicts, index build gates, graph replacement, named graphs, trim and dictionary interning. */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Rules a broken build breaks one at a time (BROKEN_RULE); the default is the one a user notices first. */
enum broken_rule {
    RULE_GATE_HOLDS_NEW_WRITERS = 1,
    RULE_BUILD_WAITS_FOR_OLD_WRITERS,
    RULE_WOKEN_WRITER_SEES_INDEX,
    RULE_OLD_WRITERS_PASS_GATE,
    RULE_LOAD_ADMITTED_IN_ONE_HOLD,
    RULE_WRITE_CHECKS_CATALOG,
    RULE_LOAD_CHECKS_OLD_INSTANCE,
    RULE_QUAD_CHECKS_GRAPH,
    RULE_CLEAR_CHECKS_QUADS,
    RULE_CREATE_MOVES_GENERATION,
    RULE_TRIM_RESPECTS_SNAPSHOTS,
    RULE_WALK_SKIPS_ABORTED,
    RULE_EDGE_IGNORES_HARMLESS_LABELS,
    RULE_LABEL_ADD_SKIPS_ADJACENCY,
    RULE_NODE_DELETE_CHECKS_EDGES,
};
#ifndef BROKEN_RULE
#define BROKEN_RULE RULE_GATE_HOLDS_NEW_WRITERS
#endif
#define BROKEN(rule) (CN_MODEL_BROKEN && BROKEN_RULE == (rule))

#define TXN_COUNT     3u
#define VERSION_SLOTS 3u
#define NO_TXN        0xffu
#define NO_KEY        0xffu

enum : uint8_t {
    KEY_NODE1,
    KEY_NODE2,
    KEY_PROPERTY,
    KEY_EDGE0,
    KEY_EDGE1,
    KEY_UNIQUE,
    KEY_PARENT,
    KEY_CHILD0,
    KEY_CHILD1,
    KEY_DICTIONARY,
    KEY_PLAIN,
    KEY_GRAPH,
    KEY_QUAD0,
    KEY_QUAD1,
    KEY_CATALOG,
    KEY_OWNER_OLD,
    KEY_OWNER_NEW,
    KEY_INDEX_OLD,
    KEY_INDEX_NEW,
    KEY_COUNT
};
enum : uint8_t { NODE_ALIVE = 1, NODE_REQUIRED_LABEL = 2, NODE_OTHER_LABEL = 4 };
enum : uint8_t { GRAPH_LIVE = 1, GRAPH_FIRST_LIVE = 3, GRAPH_FIRST_DROPPED = 2 };
enum : uint8_t { OWNER_FIRST_VALUE = 1, LOADED_VALUE = 4, NEW_INSTANCE = 1 };
enum { PHASE_IDLE, PHASE_RUN, PHASE_COMMIT, PHASE_ABORT };
enum { BUILD_IDLE, BUILD_GATE_CLOSED, BUILD_SCANNED, BUILD_READY };
enum {
    OP_EDGE_INSERT,
    OP_NODE1_DELETE,
    OP_NODE2_DELETE,
    OP_SET_PROPERTY,
    OP_LABEL_REMOVE,
    OP_LABEL_ADD,
    OP_UNIQUE_INSERT,
    OP_CHILD_INSERT,
    OP_PARENT_DELETE,
    OP_INTERN,
    OP_PLAIN_WRITE,
    OP_QUAD_INSERT,
    OP_GRAPH_DROP,
    OP_GRAPH_CLEAR,
    OP_GRAPH_CREATE,
    OP_INDEXED_WRITE,
    OP_BULK_LOAD,
    OP_COUNT
};
enum {
    STEP_WRITE_NODE1,
    STEP_WRITE_NODE2,
    STEP_WRITE_PROPERTY,
    STEP_WRITE_UNIQUE,
    STEP_WRITE_PARENT,
    STEP_WRITE_PLAIN,
    STEP_WRITE_DICTIONARY,
    STEP_WRITE_OWN_EDGE,
    STEP_WRITE_OWN_CHILD,
    STEP_WRITE_OWN_QUAD,
    STEP_RELIST_GRAPH,
    STEP_WRITE_GRAPH,
    STEP_TOMBSTONE_QUAD0,
    STEP_TOMBSTONE_QUAD1,
    STEP_WRITE_OWNER,
    STEP_WRITE_INDEX,
    STEP_WRITE_CATALOG,
    STEP_INDEX_GATE,
    STEP_LOAD_GATE,
    STEP_LOAD_REGISTER,
    STEP_CHECK,
    STEP_LOOKUP,
    STEP_END
};
enum { ACT_BEGIN, ACT_STEP, ACT_COMMIT, ACT_ROLLBACK, ACT_BUILD_START, ACT_BUILD_SCAN, ACT_BUILD_PUBLISH, ACT_TRIM };
enum { CHECK_OK, CHECK_CONFLICT, CHECK_ABORT };

static const uint8_t program[OP_COUNT][5] = {
    [OP_EDGE_INSERT] = {STEP_WRITE_OWN_EDGE, STEP_CHECK, STEP_END},
    [OP_NODE1_DELETE] = {STEP_WRITE_NODE1, STEP_WRITE_PROPERTY, STEP_CHECK, STEP_END},
    [OP_NODE2_DELETE] = {STEP_WRITE_NODE2, STEP_CHECK, STEP_END},
    [OP_SET_PROPERTY] = {STEP_WRITE_PROPERTY, STEP_WRITE_NODE1, STEP_END},
    [OP_LABEL_REMOVE] = {STEP_WRITE_NODE1, STEP_CHECK, STEP_END},
    [OP_LABEL_ADD] = {STEP_WRITE_NODE1, STEP_CHECK, STEP_END},
    [OP_UNIQUE_INSERT] = {STEP_WRITE_UNIQUE, STEP_CHECK, STEP_END},
    [OP_CHILD_INSERT] = {STEP_WRITE_OWN_CHILD, STEP_CHECK, STEP_END},
    [OP_PARENT_DELETE] = {STEP_WRITE_PARENT, STEP_CHECK, STEP_END},
    [OP_INTERN] = {STEP_LOOKUP, STEP_WRITE_DICTIONARY, STEP_END},
    [OP_PLAIN_WRITE] = {STEP_WRITE_PLAIN, STEP_END},
    [OP_QUAD_INSERT] = {STEP_RELIST_GRAPH, STEP_WRITE_OWN_QUAD, STEP_CHECK, STEP_END},
    [OP_GRAPH_DROP] = {STEP_WRITE_GRAPH, STEP_TOMBSTONE_QUAD0, STEP_TOMBSTONE_QUAD1, STEP_CHECK, STEP_END},
    [OP_GRAPH_CLEAR] = {STEP_WRITE_GRAPH, STEP_TOMBSTONE_QUAD0, STEP_TOMBSTONE_QUAD1, STEP_CHECK, STEP_END},
    [OP_GRAPH_CREATE] = {STEP_WRITE_GRAPH, STEP_CHECK, STEP_END},
    [OP_INDEXED_WRITE] = {STEP_INDEX_GATE, STEP_WRITE_OWNER, STEP_WRITE_INDEX, STEP_CHECK, STEP_END},
    [OP_BULK_LOAD] = {STEP_LOAD_GATE, STEP_LOAD_REGISTER, STEP_WRITE_CATALOG, STEP_CHECK, STEP_END},
};

/* Operation pairs a cross-key check may stop, in either order; same-key conflicts need no entry. */
static const uint8_t cross_key_pairs[][2] = {
    {OP_EDGE_INSERT, OP_NODE1_DELETE},   {OP_EDGE_INSERT, OP_NODE2_DELETE}, {OP_EDGE_INSERT, OP_LABEL_REMOVE},
    {OP_CHILD_INSERT, OP_PARENT_DELETE}, {OP_QUAD_INSERT, OP_GRAPH_DROP},   {OP_QUAD_INSERT, OP_GRAPH_CLEAR},
    {OP_QUAD_INSERT, OP_GRAPH_CREATE},   {OP_INDEXED_WRITE, OP_BULK_LOAD},
};

static const uint8_t first_base_value[KEY_COUNT] = {
    [KEY_NODE1] = NODE_ALIVE | NODE_REQUIRED_LABEL,
    [KEY_NODE2] = NODE_ALIVE,
    [KEY_PROPERTY] = 1,
    [KEY_PARENT] = 1,
    [KEY_OWNER_OLD] = OWNER_FIRST_VALUE,
};

typedef struct {
    const char *name;
    uint32_t operations[TXN_COUNT]; /* one bit per operation the transaction may run */
    uint8_t steady_writer;          /* writes a key nobody else writes, so it always commits */
    uint8_t graph_base;
    bool trims, builds_index;
} scenario;

#define BIT(op) (1u << (op))

static constexpr uint32_t element_operations =
    BIT(OP_EDGE_INSERT) | BIT(OP_NODE1_DELETE) | BIT(OP_NODE2_DELETE) | BIT(OP_SET_PROPERTY) | BIT(OP_LABEL_REMOVE) |
    BIT(OP_LABEL_ADD) | BIT(OP_UNIQUE_INSERT) | BIT(OP_CHILD_INSERT) | BIT(OP_PARENT_DELETE) | BIT(OP_INTERN);
static constexpr uint32_t named_graph_operations =
    BIT(OP_QUAD_INSERT) | BIT(OP_GRAPH_DROP) | BIT(OP_GRAPH_CLEAR) | BIT(OP_GRAPH_CREATE);

static const scenario scenarios[] = {
    {.name = "graph elements",
     .operations = {element_operations, element_operations, BIT(OP_PLAIN_WRITE)},
     .steady_writer = 2,
     .graph_base = GRAPH_FIRST_LIVE,
     .trims = true},
    {.name = "named graph listed",
     .operations = {named_graph_operations, named_graph_operations, BIT(OP_PLAIN_WRITE)},
     .steady_writer = 2,
     .graph_base = GRAPH_FIRST_LIVE},
    {.name = "named graph dropped",
     .operations = {named_graph_operations, named_graph_operations, BIT(OP_PLAIN_WRITE)},
     .steady_writer = 2,
     .graph_base = GRAPH_FIRST_DROPPED},
    /* Three writers of one key, so an aborted version can sit on top of a committed one. */
    {.name = "trim and aborted versions",
     .operations = {BIT(OP_EDGE_INSERT) | BIT(OP_NODE1_DELETE) | BIT(OP_SET_PROPERTY),
                    BIT(OP_EDGE_INSERT) | BIT(OP_NODE1_DELETE) | BIT(OP_SET_PROPERTY), BIT(OP_SET_PROPERTY)},
     .steady_writer = NO_TXN,
     .graph_base = GRAPH_FIRST_LIVE,
     .trims = true},
    {.name = "index build and bulk load",
     .operations = {BIT(OP_INDEXED_WRITE) | BIT(OP_BULK_LOAD), BIT(OP_INDEXED_WRITE), BIT(OP_PLAIN_WRITE)},
     .steady_writer = 2,
     .graph_base = GRAPH_FIRST_LIVE,
     .trims = true,
     .builds_index = true},
};

static const char *const operation_name[OP_COUNT] = {
    "relationship insert", "node 1 delete", "node 2 delete", "set property",  "label removal", "label addition",
    "unique insert",       "child insert",  "parent delete", "intern",        "plain write",   "quad insert",
    "graph drop",          "graph clear",   "graph create",  "indexed write", "bulk load",
};

static const char *const step_name[STEP_END + 1] = {
    "write node 1",
    "write node 2",
    "write property",
    "write unique key",
    "write parent",
    "write plain key",
    "write dictionary entry",
    "write relationship",
    "write child",
    "write quad",
    "list the graph again",
    "write graph entry",
    "tombstone quad of T0",
    "tombstone quad of T1",
    "write the property",
    "write the index entry",
    "write the graph's catalog entry",
    "pass the index gate",
    "pass the index gate",
    "register its snapshot",
    "check",
    "look up the dictionary",
    "end",
};

static const char *const key_name[KEY_COUNT] = {
    "node 1",        "node 2",       "property",        "relationship of T0", "relationship of T1",
    "unique key",    "parent",       "child of T0",     "child of T1",        "dictionary entry",
    "plain key",     "named graph",  "quad of T0",      "quad of T1",         "graph catalog entry",
    "indexed owner", "loaded owner", "old index entry", "loaded index entry",
};

typedef struct {
    uint8_t scenario, clock, registration_counter;
    uint8_t build_phase, gate_registration, built_instance, built_value, ready_csn;
    uint8_t phase[TXN_COUNT], operation[TXN_COUNT], program_step[TXN_COUNT], snapshot[TXN_COUNT];
    uint8_t commit_seq[TXN_COUNT], registration[TXN_COUNT], interned_id[TXN_COUNT];
    uint8_t graph_instance[TXN_COUNT], maintains_index[TXN_COUNT];
    uint8_t written_keys[TXN_COUNT][(KEY_COUNT + 7) / 8];
    uint8_t base_value[KEY_COUNT], version_count[KEY_COUNT];
    uint8_t version[KEY_COUNT][VERSION_SLOTS]; /* writer in the top two bits, value below */
} model_state;

#define MODEL_NAME       "write_conflicts"
#define MODEL_MAX_ACTS   64
#define MODEL_MAX_STATES (1u << 21)
#include "state_search.h"

static uint8_t version_writer(const model_state *state, uint8_t key, uint8_t slot)
{
    return (uint8_t)(state->version[key][slot] >> 6);
}

static uint8_t version_value(const model_state *state, uint8_t key, uint8_t slot)
{
    return (uint8_t)(state->version[key][slot] & 63u);
}

static bool cross_key_pair(uint8_t first_op, uint8_t second_op)
{
    for (size_t i = 0; i < sizeof cross_key_pairs / sizeof cross_key_pairs[0]; i++) {
        if ((cross_key_pairs[i][0] == first_op && cross_key_pairs[i][1] == second_op) ||
            (cross_key_pairs[i][0] == second_op && cross_key_pairs[i][1] == first_op))
            return true;
    }
    return false;
}

static bool committed_by(const model_state *state, uint8_t writer, uint8_t snapshot)
{
    return state->phase[writer] == PHASE_COMMIT && state->commit_seq[writer] <= snapshot;
}

/* Versions of one key commit in install order, so the newest committed one at or before snapshot is the value. */
static uint8_t committed_at(const model_state *state, uint8_t key, uint8_t snapshot)
{
    for (uint8_t i = state->version_count[key]; i-- > 0;) {
        if (committed_by(state, version_writer(state, key, i), snapshot)) return version_value(state, key, i);
    }
    return state->base_value[key];
}

static uint8_t view(const model_state *state, uint8_t reader, uint8_t key)
{
    for (uint8_t i = state->version_count[key]; i-- > 0;) {
        if (version_writer(state, key, i) == reader) return version_value(state, key, i);
    }
    return committed_at(state, key, state->snapshot[reader]);
}

/* The newest committed value whatever the snapshot: dictionary lookups and the invariants read this. */
static uint8_t latest(const model_state *state, uint8_t key)
{
    return committed_at(state, key, state->clock);
}

static uint8_t count_present(const model_state *state, uint8_t key)
{
    uint8_t n = (uint8_t)(state->base_value[key] != 0);
    for (uint8_t i = 0; i < state->version_count[key]; i++) {
        if (state->phase[version_writer(state, key, i)] == PHASE_COMMIT && version_value(state, key, i) != 0) n++;
    }
    return n;
}

/* A version another transaction's write or check must respect: still running, or committed after its snapshot. */
static bool blocks(const model_state *state, uint8_t txn, uint8_t writer)
{
    return writer != txn && (state->phase[writer] == PHASE_RUN || (state->phase[writer] == PHASE_COMMIT &&
                                                                   state->commit_seq[writer] > state->snapshot[txn]));
}

/* The install walk stops at the newest version not left by an aborted transaction. */
static bool same_key_block(const model_state *state, uint8_t txn, uint8_t key)
{
    for (uint8_t i = state->version_count[key]; i-- > 0;) {
        uint8_t writer = version_writer(state, key, i);
        if (state->phase[writer] == PHASE_ABORT && !BROKEN(RULE_WALK_SKIPS_ABORTED)) continue;
        return blocks(state, txn, writer);
    }
    return false;
}

static bool other_live(const model_state *state, uint8_t txn, uint8_t key, uint8_t *who)
{
    for (uint8_t i = 0; i < state->version_count[key]; i++) {
        if (blocks(state, txn, version_writer(state, key, i))) {
            *who = version_writer(state, key, i);
            return true;
        }
    }
    return false;
}

/* A node version that deletes the node or drops the label the relationship type requires. */
static bool endpoint_broken(uint8_t key, uint8_t value)
{
    uint8_t needed = (uint8_t)(key == KEY_NODE1 ? NODE_ALIVE | NODE_REQUIRED_LABEL : NODE_ALIVE);
    return (value & needed) != needed;
}

static bool other_breaking(const model_state *state, uint8_t txn, uint8_t key, uint8_t *who)
{
    uint8_t labels = NODE_REQUIRED_LABEL | NODE_OTHER_LABEL;
    for (uint8_t i = 0; i < state->version_count[key]; i++) {
        uint8_t value = version_value(state, key, i);
        bool breaks = endpoint_broken(key, value) ||
                      (BROKEN(RULE_EDGE_IGNORES_HARMLESS_LABELS) && ((value ^ view(state, txn, key)) & labels) != 0);
        if (blocks(state, txn, version_writer(state, key, i)) && breaks) {
            *who = version_writer(state, key, i);
            return true;
        }
    }
    return false;
}

static bool edge_visible(const model_state *state, uint8_t txn)
{
    return view(state, txn, KEY_EDGE0) == 1 || view(state, txn, KEY_EDGE1) == 1;
}

static bool graph_live(uint8_t value)
{
    return (value & GRAPH_LIVE) != 0;
}

static uint8_t next_generation(uint8_t value)
{
    return (uint8_t)((((value >> 1) + 1u) << 1) | GRAPH_LIVE);
}

static bool index_visible(const model_state *state, uint8_t txn)
{
    return state->ready_csn != 0 && state->ready_csn <= state->snapshot[txn];
}

static bool gate_closed(const model_state *state)
{
    return state->build_phase == BUILD_GATE_CLOSED || state->build_phase == BUILD_SCANNED;
}

static bool pre_ok(const model_state *state, uint8_t txn, uint8_t operation)
{
    uint8_t node1 = view(state, txn, KEY_NODE1);
    switch (operation) {
    case OP_EDGE_INSERT:
        return !endpoint_broken(KEY_NODE1, node1) && !endpoint_broken(KEY_NODE2, view(state, txn, KEY_NODE2));
    case OP_NODE1_DELETE:
    case OP_LABEL_ADD: return (node1 & NODE_ALIVE) != 0;
    case OP_NODE2_DELETE: return (view(state, txn, KEY_NODE2) & NODE_ALIVE) != 0;
    case OP_SET_PROPERTY: return (node1 & NODE_ALIVE) != 0 && view(state, txn, KEY_PROPERTY) != 0;
    case OP_LABEL_REMOVE: return !endpoint_broken(KEY_NODE1, node1);
    case OP_CHILD_INSERT:
    case OP_PARENT_DELETE: return view(state, txn, KEY_PARENT) == 1;
    case OP_GRAPH_DROP:
    case OP_GRAPH_CLEAR: return graph_live(view(state, txn, KEY_GRAPH));
    case OP_GRAPH_CREATE: return !graph_live(view(state, txn, KEY_GRAPH));
    default: return true;
    }
}

static uint8_t value_for(const model_state *state, uint8_t txn, uint8_t operation, uint8_t key)
{
    uint8_t seen = view(state, txn, key);
    switch (operation) {
    case OP_SET_PROPERTY: return key == KEY_PROPERTY ? (uint8_t)(txn + 2u) : seen;
    case OP_GRAPH_CLEAR: return key == KEY_GRAPH ? seen : 0;
    case OP_LABEL_REMOVE: return (uint8_t)(seen & ~NODE_REQUIRED_LABEL);
    case OP_LABEL_ADD: return (uint8_t)(seen | NODE_OTHER_LABEL);
    case OP_INTERN: return (uint8_t)(txn + 1u);
    case OP_QUAD_INSERT: return key == KEY_GRAPH ? next_generation(seen) : 1;
    case OP_GRAPH_DROP: return key == KEY_GRAPH ? (uint8_t)(seen & ~GRAPH_LIVE) : 0;
    case OP_GRAPH_CREATE:
        return BROKEN(RULE_CREATE_MOVES_GENERATION) ? (uint8_t)(seen | GRAPH_LIVE) : next_generation(seen);
    case OP_INDEXED_WRITE: return (uint8_t)(txn + 2u);
    case OP_BULK_LOAD: return NEW_INSTANCE;
    case OP_NODE1_DELETE:
    case OP_NODE2_DELETE:
    case OP_PARENT_DELETE: return 0;
    default: return 1;
    }
}

/* The key a write step installs, or NO_KEY when the step has nothing to write for this transaction. */
static uint8_t key_of(const model_state *state, uint8_t txn, uint8_t code)
{
    switch (code) {
    case STEP_WRITE_NODE1: return KEY_NODE1;
    case STEP_WRITE_NODE2: return KEY_NODE2;
    case STEP_WRITE_PROPERTY: return KEY_PROPERTY;
    case STEP_WRITE_UNIQUE: return KEY_UNIQUE;
    case STEP_WRITE_PARENT: return KEY_PARENT;
    case STEP_WRITE_PLAIN: return KEY_PLAIN;
    case STEP_WRITE_DICTIONARY: return KEY_DICTIONARY;
    case STEP_WRITE_GRAPH: return KEY_GRAPH;
    case STEP_WRITE_CATALOG: return KEY_CATALOG;
    case STEP_WRITE_OWN_EDGE: return (uint8_t)(KEY_EDGE0 + txn);
    case STEP_WRITE_OWN_CHILD: return (uint8_t)(KEY_CHILD0 + txn);
    case STEP_WRITE_OWN_QUAD: return (uint8_t)(KEY_QUAD0 + txn);
    case STEP_RELIST_GRAPH: return graph_live(view(state, txn, KEY_GRAPH)) ? NO_KEY : KEY_GRAPH;
    case STEP_TOMBSTONE_QUAD0: return view(state, txn, KEY_QUAD0) == 1 ? KEY_QUAD0 : NO_KEY;
    case STEP_TOMBSTONE_QUAD1: return view(state, txn, KEY_QUAD1) == 1 ? KEY_QUAD1 : NO_KEY;
    case STEP_WRITE_OWNER: return (uint8_t)(KEY_OWNER_OLD + state->graph_instance[txn]);
    default: return state->maintains_index[txn] ? (uint8_t)(KEY_INDEX_OLD + state->graph_instance[txn]) : NO_KEY;
    }
}

/* The checks run after the writes of the operation, so each side writes before it reads the other. */
static int check(const model_state *state, uint8_t txn, uint8_t operation, uint8_t *who)
{
    switch (operation) {
    case OP_EDGE_INSERT:
        if (other_breaking(state, txn, KEY_NODE1, who) || other_breaking(state, txn, KEY_NODE2, who))
            return CHECK_CONFLICT;
        return CHECK_OK;
    case OP_NODE1_DELETE:
    case OP_NODE2_DELETE:
        if (edge_visible(state, txn)) return CHECK_ABORT;
        if (BROKEN(RULE_NODE_DELETE_CHECKS_EDGES)) return CHECK_OK;
        if (other_live(state, txn, KEY_EDGE0, who) || other_live(state, txn, KEY_EDGE1, who)) return CHECK_CONFLICT;
        return CHECK_OK;
    case OP_LABEL_REMOVE:
    case OP_LABEL_ADD:
        /* Only a label set that breaks the relationship type's rule needs the adjacency. */
        if (!endpoint_broken(KEY_NODE1, view(state, txn, KEY_NODE1)) && !BROKEN(RULE_LABEL_ADD_SKIPS_ADJACENCY))
            return CHECK_OK;
        if (edge_visible(state, txn) && operation == OP_LABEL_REMOVE) return CHECK_ABORT;
        if (other_live(state, txn, KEY_EDGE0, who) || other_live(state, txn, KEY_EDGE1, who)) return CHECK_CONFLICT;
        return CHECK_OK;
    case OP_UNIQUE_INSERT:
        /* A value held by a committed, undeleted element is a duplicate whatever the snapshot. */
        if (latest(state, KEY_UNIQUE) == 1) return CHECK_ABORT;
        if (other_live(state, txn, KEY_UNIQUE, who)) return CHECK_CONFLICT;
        return CHECK_OK;
    case OP_CHILD_INSERT: return other_live(state, txn, KEY_PARENT, who) ? CHECK_CONFLICT : CHECK_OK;
    case OP_PARENT_DELETE:
        if (view(state, txn, KEY_CHILD0) == 1 || view(state, txn, KEY_CHILD1) == 1) return CHECK_ABORT;
        if (other_live(state, txn, KEY_CHILD0, who) || other_live(state, txn, KEY_CHILD1, who)) return CHECK_CONFLICT;
        return CHECK_OK;
    case OP_QUAD_INSERT:
        if (BROKEN(RULE_QUAD_CHECKS_GRAPH)) return CHECK_OK;
        return other_live(state, txn, KEY_GRAPH, who) ? CHECK_CONFLICT : CHECK_OK;
    case OP_GRAPH_CLEAR:
    case OP_GRAPH_DROP:
    case OP_GRAPH_CREATE:
        if (operation == OP_GRAPH_CLEAR && BROKEN(RULE_CLEAR_CHECKS_QUADS)) return CHECK_OK;
        if (other_live(state, txn, KEY_QUAD0, who) || other_live(state, txn, KEY_QUAD1, who)) return CHECK_CONFLICT;
        return CHECK_OK;
    case OP_INDEXED_WRITE:
        if (BROKEN(RULE_WRITE_CHECKS_CATALOG)) return CHECK_OK;
        return other_live(state, txn, KEY_CATALOG, who) ? CHECK_CONFLICT : CHECK_OK;
    case OP_BULK_LOAD:
        if (BROKEN(RULE_LOAD_CHECKS_OLD_INSTANCE)) return CHECK_OK;
        if (other_live(state, txn, KEY_OWNER_OLD, who) || other_live(state, txn, KEY_INDEX_OLD, who))
            return CHECK_CONFLICT;
        return CHECK_OK;
    default: return CHECK_OK;
    }
}

static bool install(model_state *state, uint8_t txn, uint8_t key, uint8_t value)
{
    uint8_t count = state->version_count[key];
    if (count == VERSION_SLOTS) return false;
    state->version[key][count] = (uint8_t)(txn << 6 | value);
    state->version_count[key] = (uint8_t)(count + 1u);
    state->written_keys[txn][key / 8] = (uint8_t)(state->written_keys[txn][key / 8] | 1u << (key % 8));
    return true;
}

/* Aborted versions stay until the trim removes them; every walk skips them. */
static void abort_txn(model_state *state, uint8_t txn)
{
    state->phase[txn] = PHASE_ABORT;
}

static void register_snapshot(model_state *state, uint8_t txn)
{
    state->registration[txn] = state->registration_counter++;
    state->snapshot[txn] = state->clock;
}

static uint8_t merge_horizon(const model_state *state)
{
    uint8_t horizon = state->clock;
    for (uint8_t txn = 0; txn < TXN_COUNT && !BROKEN(RULE_TRIM_RESPECTS_SNAPSHOTS); txn++) {
        if (state->phase[txn] == PHASE_RUN && state->snapshot[txn] < horizon) horizon = state->snapshot[txn];
    }
    return horizon;
}

static bool trimmable(const model_state *state, uint8_t key, uint8_t slot, uint8_t horizon)
{
    uint8_t writer = version_writer(state, key, slot);
    return state->phase[writer] == PHASE_ABORT || committed_by(state, writer, horizon);
}

/* Drain and trim of one key: versions committed at or below the horizon fold into the base and leave the delta. */
static void trim_key(model_state *state, uint8_t key)
{
    uint8_t horizon = merge_horizon(state), kept = 0;
    state->base_value[key] = committed_at(state, key, horizon);
    for (uint8_t i = 0; i < state->version_count[key]; i++) {
        if (!trimmable(state, key, i, horizon)) state->version[key][kept++] = state->version[key][i];
    }
    for (uint8_t i = kept; i < VERSION_SLOTS; i++) state->version[key][i] = 0;
    state->version_count[key] = kept;
}

static bool old_writers_running(const model_state *state)
{
    for (uint8_t txn = 0; txn < TXN_COUNT; txn++) {
        if (state->phase[txn] == PHASE_RUN && state->registration[txn] != 0 &&
            state->registration[txn] < state->gate_registration)
            return true;
    }
    return false;
}

/* A step that waits at the index gate, holding nothing, until the build publishes. */
static bool waits_at_gate(const model_state *state, uint8_t txn, uint8_t code)
{
    if (!gate_closed(state)) return false;
    if (code == STEP_LOAD_GATE) return true;
    if (code != STEP_INDEX_GATE) return false;
    if (state->registration[txn] < state->gate_registration) return BROKEN(RULE_OLD_WRITERS_PASS_GATE);
    return !BROKEN(RULE_GATE_HOLDS_NEW_WRITERS);
}

static uint32_t encode(uint8_t kind, uint8_t actor, uint8_t arg)
{
    return (uint32_t)kind << 16 | (uint32_t)actor << 8 | arg;
}

static int model_acts(const model_state *state, uint32_t *out)
{
    const scenario *setup = &scenarios[state->scenario];
    int n = 0;
    for (uint8_t txn = 0; txn < TXN_COUNT; txn++) {
        if (state->phase[txn] == PHASE_IDLE) {
            for (uint32_t operation = 0; operation < OP_COUNT; operation++) {
                if (setup->operations[txn] & BIT(operation)) out[n++] = encode(ACT_BEGIN, txn, (uint8_t)operation);
            }
        } else if (state->phase[txn] == PHASE_RUN) {
            uint8_t code = program[state->operation[txn]][state->program_step[txn]];
            if (code == STEP_END)
                out[n++] = encode(ACT_COMMIT, txn, 0);
            else if (!waits_at_gate(state, txn, code))
                out[n++] = encode(ACT_STEP, txn, code);
            if (txn != setup->steady_writer) out[n++] = encode(ACT_ROLLBACK, txn, 0);
        }
    }
    if (setup->builds_index) {
        if (state->build_phase == BUILD_IDLE) out[n++] = encode(ACT_BUILD_START, 0, 0);
        if (state->build_phase == BUILD_GATE_CLOSED &&
            (!old_writers_running(state) || BROKEN(RULE_BUILD_WAITS_FOR_OLD_WRITERS)))
            out[n++] = encode(ACT_BUILD_SCAN, 0, 0);
        if (state->build_phase == BUILD_SCANNED) out[n++] = encode(ACT_BUILD_PUBLISH, 0, 0);
    }
    if (setup->trims) {
        uint8_t horizon = merge_horizon(state);
        for (uint8_t key = 0; key < KEY_COUNT; key++) {
            for (uint8_t i = 0; i < state->version_count[key]; i++) {
                if (trimmable(state, key, i, horizon)) {
                    out[n++] = encode(ACT_TRIM, 0, key);
                    break;
                }
            }
        }
    }
    return n;
}

/* A cross-key conflict is legal only between operations a rule relates; anything else is a false conflict. */
static const char *conflict_result(const model_state *state, uint8_t txn, uint8_t who)
{
    if (cross_key_pair(state->operation[txn], state->operation[who])) return NULL;
    return "a write failed with a conflict against a change that cannot break it";
}

static const char *apply_step(const model_state *before, uint8_t txn, model_state *after)
{
    uint8_t operation = before->operation[txn];
    uint8_t code = program[operation][before->program_step[txn]];
    if (before->program_step[txn] == 0 && !pre_ok(before, txn, operation)) {
        abort_txn(after, txn);
        return NULL;
    }
    switch (code) {
    case STEP_LOOKUP: {
        uint8_t value = latest(before, KEY_DICTIONARY);
        after->interned_id[txn] = value;
        after->program_step[txn] = (uint8_t)(value != 0 ? 2 : 1);
        return NULL;
    }
    case STEP_CHECK: {
        uint8_t who = 0;
        int result = check(before, txn, operation, &who);
        if (result == CHECK_CONFLICT) {
            const char *error = conflict_result(before, txn, who);
            if (error != NULL) return error;
        }
        if (result == CHECK_OK)
            after->program_step[txn]++;
        else
            abort_txn(after, txn);
        return NULL;
    }
    case STEP_INDEX_GATE:
        /* A woken writer whose snapshot misses the published index fails with a retryable conflict. */
        if (before->ready_csn > before->snapshot[txn] && !BROKEN(RULE_WOKEN_WRITER_SEES_INDEX)) {
            abort_txn(after, txn);
            return NULL;
        }
        after->graph_instance[txn] = view(before, txn, KEY_CATALOG);
        after->maintains_index[txn] = index_visible(before, txn);
        after->program_step[txn]++;
        return NULL;
    case STEP_LOAD_GATE:
    case STEP_LOAD_REGISTER:
        /* The load checks the gates and registers in one hold of the snapshot-table lock. */
        if (code == STEP_LOAD_GATE && BROKEN(RULE_LOAD_ADMITTED_IN_ONE_HOLD)) {
            after->program_step[txn]++;
            return NULL;
        }
        register_snapshot(after, txn);
        after->maintains_index[txn] = index_visible(after, txn);
        after->program_step[txn] = (uint8_t)(after->program_step[txn] + (code == STEP_LOAD_GATE ? 2 : 1));
        return NULL;
    default: break;
    }

    uint8_t key = key_of(before, txn, code);
    if (key == NO_KEY) {
        after->program_step[txn]++;
        return NULL;
    }
    if (same_key_block(before, txn, key)) {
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

static const char *model_apply(const model_state *before, uint32_t action, model_state *after)
{
    uint8_t kind = (uint8_t)(action >> 16), actor = (uint8_t)(action >> 8), arg = (uint8_t)action;
    *after = *before;
    switch (kind) {
    case ACT_BEGIN:
        after->phase[actor] = PHASE_RUN;
        after->operation[actor] = arg;
        /* A bulk load registers its snapshot only when it is admitted. */
        if (arg != OP_BULK_LOAD) register_snapshot(after, actor);
        return NULL;
    case ACT_COMMIT:
        after->clock++;
        after->phase[actor] = PHASE_COMMIT;
        after->commit_seq[actor] = after->clock;
        if (before->operation[actor] == OP_BULK_LOAD) {
            after->base_value[KEY_OWNER_NEW] = LOADED_VALUE;
            after->base_value[KEY_INDEX_NEW] = before->maintains_index[actor] ? LOADED_VALUE : 0;
        }
        return NULL;
    case ACT_ROLLBACK: abort_txn(after, actor); return NULL;
    case ACT_BUILD_START:
        after->build_phase = BUILD_GATE_CLOSED;
        after->gate_registration = before->registration_counter;
        return NULL;
    case ACT_BUILD_SCAN:
        after->build_phase = BUILD_SCANNED;
        after->built_instance = latest(before, KEY_CATALOG);
        after->built_value = latest(before, (uint8_t)(KEY_OWNER_OLD + after->built_instance));
        return NULL;
    case ACT_BUILD_PUBLISH:
        after->build_phase = BUILD_READY;
        after->ready_csn = ++after->clock;
        after->base_value[KEY_INDEX_OLD + before->built_instance] = before->built_value;
        return NULL;
    case ACT_TRIM: trim_key(after, arg); return NULL;
    default: return apply_step(before, actor, after);
    }
}

static bool wrote_key(const model_state *state, uint8_t txn, uint8_t key)
{
    return (state->written_keys[txn][key / 8] >> (key % 8) & 1u) != 0;
}

/* Two overlapping committed transactions that a rule should have kept apart, or NULL. */
static const char *overlap_violation(const model_state *state, uint8_t txn_a, uint8_t txn_b)
{
    bool wrote_a = false, wrote_b = false;
    for (uint8_t key = 0; key < KEY_COUNT; key++) {
        if (wrote_key(state, txn_a, key) && wrote_key(state, txn_b, key))
            return "an update was lost: a transaction overwrote a change it never saw";
        wrote_a = wrote_a || wrote_key(state, txn_a, key);
        wrote_b = wrote_b || wrote_key(state, txn_b, key);
    }
    if (wrote_a && wrote_b && cross_key_pair(state->operation[txn_a], state->operation[txn_b]))
        return "two changes that a conflict rule keeps apart both committed";
    return NULL;
}

/* The newest committed version's writer, or NO_TXN when the base holds the value. */
static uint8_t latest_writer(const model_state *state, uint8_t key)
{
    for (uint8_t i = state->version_count[key]; i-- > 0;) {
        if (state->phase[version_writer(state, key, i)] == PHASE_COMMIT) return version_writer(state, key, i);
    }
    return NO_TXN;
}

static const char *graph_invariants(const model_state *state)
{
    uint8_t graph = latest(state, KEY_GRAPH), graph_writer = latest_writer(state, KEY_GRAPH);
    for (uint8_t key = KEY_QUAD0; key <= KEY_QUAD1; key++) {
        if (latest(state, key) != 1) continue;
        if (!graph_live(graph)) return "a quad is in a dropped graph";
        uint8_t quad_writer = latest_writer(state, key);
        if (graph_writer != NO_TXN && quad_writer != NO_TXN && graph_writer != quad_writer &&
            state->commit_seq[graph_writer] > state->snapshot[quad_writer])
            return "a quad survived a graph clear or drop that it never saw";
    }
    uint8_t previous = state->base_value[KEY_GRAPH];
    for (uint8_t i = 0; i < state->version_count[KEY_GRAPH]; i++) {
        if (state->phase[version_writer(state, KEY_GRAPH, i)] != PHASE_COMMIT) continue;
        uint8_t value = version_value(state, KEY_GRAPH, i);
        if (!graph_live(previous) && graph_live(value) && value >> 1 <= previous >> 1)
            return "a re-created graph reused the generation of the dropped one";
        previous = value;
    }
    return NULL;
}

static const char *index_and_load_invariants(const model_state *state)
{
    if (state->ready_csn != 0) {
        uint8_t instance = latest(state, KEY_CATALOG);
        if (latest(state, (uint8_t)(KEY_INDEX_OLD + instance)) != latest(state, (uint8_t)(KEY_OWNER_OLD + instance)))
            return "the index finds a value other than the property's current value";
    }
    for (uint8_t load = 0; load < TXN_COUNT; load++) {
        if (state->phase[load] != PHASE_COMMIT || state->operation[load] != OP_BULK_LOAD) continue;
        for (uint8_t txn = 0; txn < TXN_COUNT; txn++) {
            if (state->phase[txn] == PHASE_COMMIT && wrote_key(state, txn, KEY_OWNER_OLD) &&
                state->commit_seq[txn] > state->snapshot[load])
                return "a committed write vanished when a bulk load replaced its graph";
        }
    }
    return NULL;
}

static const char *invariants(const model_state *state)
{
    uint8_t steady = scenarios[state->scenario].steady_writer;
    if (steady != NO_TXN && state->phase[steady] == PHASE_ABORT) return "a writer that conflicts with nobody failed";
    uint8_t node1 = latest(state, KEY_NODE1), node2 = latest(state, KEY_NODE2);
    for (uint8_t key = KEY_EDGE0; key <= KEY_EDGE1; key++) {
        if (latest(state, key) == 1 && (endpoint_broken(KEY_NODE1, node1) || endpoint_broken(KEY_NODE2, node2)))
            return "a relationship points to a deleted node or to one without its required label";
    }
    if (latest(state, KEY_PROPERTY) != 0 && (node1 & NODE_ALIVE) == 0) return "a property belongs to a deleted node";
    for (uint8_t key = KEY_CHILD0; key <= KEY_CHILD1; key++) {
        if (latest(state, key) == 1 && latest(state, KEY_PARENT) != 1) return "a child row has no parent";
    }
    const char *error = graph_invariants(state);
    if (error == NULL) error = index_and_load_invariants(state);
    if (error != NULL) return error;
    if (count_present(state, KEY_UNIQUE) > 1) return "two live elements hold one unique key value";
    if (count_present(state, KEY_DICTIONARY) > 1) return "one dictionary entry has two ids";
    for (uint8_t txn = 0; txn < TXN_COUNT; txn++) {
        if (state->phase[txn] == PHASE_COMMIT && state->operation[txn] == OP_INTERN &&
            state->interned_id[txn] != latest(state, KEY_DICTIONARY))
            return "a committed transaction uses an id other than its dictionary entry's";
    }
    /* Checked last, so a trace names the damage a user would see before the overlap that caused it. */
    for (uint8_t txn_a = 0; txn_a < TXN_COUNT; txn_a++) {
        for (uint8_t txn_b = 0; txn_b < TXN_COUNT; txn_b++) {
            if (txn_a == txn_b || state->phase[txn_a] != PHASE_COMMIT || state->phase[txn_b] != PHASE_COMMIT ||
                state->commit_seq[txn_a] >= state->commit_seq[txn_b] ||
                state->snapshot[txn_b] >= state->commit_seq[txn_a])
                continue;
            error = overlap_violation(state, txn_a, txn_b);
            if (error != NULL) return error;
        }
    }
    return NULL;
}

static const char *model_check(const model_state *state, const uint32_t *acts, int n)
{
    const scenario *setup = &scenarios[state->scenario];
    bool progress = false, unfinished = setup->builds_index && state->build_phase != BUILD_READY;
    for (int i = 0; i < n; i++) {
        uint8_t kind = (uint8_t)(acts[i] >> 16);
        progress = progress || (kind != ACT_ROLLBACK && kind != ACT_TRIM);
    }
    for (uint8_t txn = 0; txn < TXN_COUNT; txn++) unfinished = unfinished || state->phase[txn] == PHASE_RUN;
    if (!progress && unfinished) return "a writer and the index build wait for each other until one is cancelled";
    if (n == 0 && setup->steady_writer != NO_TXN && state->phase[setup->steady_writer] != PHASE_COMMIT)
        return "a writer that conflicts with nobody never committed";
    return invariants(state);
}

static void model_print(const model_state *before, uint32_t action)
{
    uint8_t kind = (uint8_t)(action >> 16), actor = (uint8_t)(action >> 8), arg = (uint8_t)action;
    switch (kind) {
    case ACT_BEGIN: printf("T%u begin %s", actor, operation_name[arg]); break;
    case ACT_STEP:
        if (arg <= STEP_WRITE_INDEX && key_of(before, actor, arg) == NO_KEY)
            printf("T%u skips: %s", actor, step_name[arg]);
        else
            printf("T%u %s", actor, step_name[arg]);
        break;
    case ACT_COMMIT: printf("T%u commit", actor); break;
    case ACT_ROLLBACK: printf("T%u rollback", actor); break;
    case ACT_BUILD_START: printf("index build closes its gate"); break;
    case ACT_BUILD_SCAN: printf("index build scans the graph"); break;
    case ACT_BUILD_PUBLISH: printf("index build publishes the index and opens the gate"); break;
    default: printf("trim folds old versions of %s at horizon %u", key_name[arg], merge_horizon(before)); break;
    }
}

int main(void)
{
    uint32_t total = 0;
    for (size_t i = 0; i < sizeof scenarios / sizeof scenarios[0]; i++) {
        model_state init;
        memset(&init, 0, sizeof init);
        init.scenario = (uint8_t)i;
        init.registration_counter = 1;
        memcpy(init.base_value, first_base_value, sizeof init.base_value);
        init.base_value[KEY_GRAPH] = scenarios[i].graph_base;
        uint32_t n = 0;
        int result = search_run(&init, &n);
        if (result != 0) {
            printf("in scenario: %s\n", scenarios[i].name);
            return result;
        }
        printf("%s, %s: %u states, no violation\n", MODEL_NAME, scenarios[i].name, n);
        total += n;
    }
    printf("%s: %u states explored, no violation\n", MODEL_NAME, total);
    return 0;
}
