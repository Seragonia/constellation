/* Drain, trim, purge and page release of the base trees and the delta, against readers, a scan, checkpoints and
   crashes. */
#include <stdbool.h>
#include <stdint.h>

enum key { KEY_A, KEY_C, KEY_D, KEY_B, KEY_COUNT };
enum entry_kind { ENTRY_PUT, ENTRY_TOMBSTONE, ENTRY_ADD };
enum tree { TREE_PLAIN, TREE_SUM, TREE_COUNT };
enum root { ROOT_META, ROOT_DELTA, ROOT_BASE_PLAIN, ROOT_BASE_SUM, ROOT_GRAPH, ROOT_COUNT };
enum page_status { PAGE_FREE, PAGE_LIVE, PAGE_FREED };
enum writer_state { WRITER_IDLE, WRITER_ACTIVE, WRITER_COMMITTED, WRITER_ABORTED };
enum reader_phase { READER_IDLE, READER_ACTIVE, READER_ENDED };
enum reader_step { READER_START, READER_END, READER_READ_ISSUE, READER_READ_COMPLETE, READER_STEP_COUNT };
enum drain_phase { DRAIN_IDLE, DRAIN_FROZEN, DRAIN_BUILT, DRAIN_SPLICED };
/* Each scenario is searched apart, so their states add up instead of multiplying. */
enum scenario { SCENARIO_RECOVERY, SCENARIO_SCAN, SCENARIO_READERS, SCENARIO_COUNT };

enum {
    WRITER_COUNT = 4, /* writer w has transaction id w and commits with csn w; index 0 is unused */
    READER_COUNT = 2,
    FROZEN_MAX = 2,
    PAGE_COUNT = 16,
    DRAIN_STEP_MAX = 2,
    OLD_TXN_SNAPSHOT = 1,
    GRAPH_REPLACED_CSN = 2,
    GRAPH_ROWS = 1,
    OUTCOME_WINDOW = 1, /* later checkpointed commits a status entry outlives */
    PLAIN_KEY_COUNT = KEY_B,
    NO_PAGE = 0xff,
    NO_BLOCK = 0xff,
    OLD_TXN_ENDED = 0xff,
    VIEW_CURRENT = 0,
    LARGE_VALUE_WRITER = 2,
    ENTRY_COUNT = 9,
    LARGE_ENTRY = 4,
    DELTA_ENTRY_MASK = 0x1ff,
    DELTA_LOB_SHIFT = 9,
    BASE_A_MASK = 0x3,
    BASE_C_BIT = 0x4,
    BASE_D_BIT = 0x8,
    BASE_KEYS_MASK = 0xf,
    BASE_LOB_SHIFT = 4,
    SUM_MASK = 0x7,
    FOLDED_SHIFT = 3,
    PAGE_ID_MASK = 0xf,
};

/* CN_MODEL_BROKEN=1 breaks every rule. CN_MODEL_BROKEN=rule breaks only that one. */
enum broken_rule {
    RULE_RELEASE_AFTER_VIEWS = 2,
    RULE_RELEASE_AFTER_ROOTS,
    RULE_DRAIN_ROW_IN_SPLICE,
    RULE_PUBLISH_IN_SPLICE,
    RULE_SCAN_RESEEK,
    RULE_PURGE_FREEZES,
    RULE_STATUS_WINDOW,
    RULE_FLOOR_BEFORE_REMOVAL,
};

/* W1 is committed at csn 1 before the run; W2 inserts C (a large value), updates A, deletes D and replaces graph G
   at csn 2 through the log; W3 updates A inside the drained range during a drain and commits at csn 3, through the log
   except in the recovery scenario, where it takes the checkpoint path. B is a MERGE_SUM key with one increment per
   writer. */
static const struct {
    uint8_t writer, key, kind, amount;
} delta_entry[ENTRY_COUNT] = {
    {1, KEY_A, ENTRY_PUT, 0}, {1, KEY_D, ENTRY_PUT, 0}, {1, KEY_B, ENTRY_ADD, 1},
    {2, KEY_A, ENTRY_PUT, 0}, {2, KEY_C, ENTRY_PUT, 0}, {2, KEY_D, ENTRY_TOMBSTONE, 0},
    {2, KEY_B, ENTRY_ADD, 2}, {3, KEY_A, ENTRY_PUT, 0}, {3, KEY_B, ENTRY_ADD, 4},
};

/* The snapshot that each read-write writer holds in the snapshot table while active. */
static const uint8_t writer_snapshot[WRITER_COUNT] = {0, 0, 1, 2};

enum action {
    ACT_W2_INSTALL,
    ACT_W2_COMMIT,
    ACT_W3_INSTALL,
    ACT_W3_COMMIT,
    ACT_W3_ABORT,
    ACT_OLD_TXN_END,
    ACT_SCAN_DECODE,
    ACT_SCAN_EMIT,
    ACT_DRAIN_BUILD,
    ACT_DRAIN_SPLICE,
    ACT_DRAIN_PUBLISH,
    ACT_PURGE,
    ACT_CRASH,
    ACT_READER,
    ACT_DRAIN_FREEZE = ACT_READER + READER_COUNT * READER_STEP_COUNT,
    ACT_TRIM = ACT_DRAIN_FREEZE + TREE_COUNT,
    ACT_STATUS_REMOVE = ACT_TRIM + TREE_COUNT, /* + writer id */
    ACT_RELEASE = ACT_STATUS_REMOVE + WRITER_COUNT,
    ACTION_COUNT = ACT_RELEASE + PAGE_COUNT,
};

/* epoch is the write epoch of a live page and the free epoch of a freed one. The content stays until release. */
typedef struct {
    uint8_t status, epoch;
    uint16_t content;
} page_slot;

typedef struct {
    uint8_t epoch, refs, roots[ROOT_COUNT];
} frozen_view;

typedef struct {
    uint8_t phase, snapshot, view, inflight_page;
} reader_slot;

/* The durable_ fields are what the last checkpoint's root holds. A crash keeps only them and the log. */
typedef struct {
    page_slot page[PAGE_COUNT];
    frozen_view frozen[FROZEN_MAX];
    reader_slot reader[READER_COUNT];
    uint8_t current_roots[ROOT_COUNT], durable_roots[ROOT_COUNT];
    uint8_t writer_state[WRITER_COUNT];
    uint8_t drain_row_horizon[TREE_COUNT], durable_drain_row_horizon[TREE_COUNT]; /* the KS_DRAIN rows, 0 for none */
    uint8_t epoch, published_csn, old_txn_scan_key, drain_steps; /* the old transaction's next scan key, or ended */
    uint8_t drain_phase, drain_tree, drain_horizon, drain_staged;
    uint8_t durable_epoch, checkpoint_csn, durable_staged, scan_block, scan_fold_moved, scenario;
} model_state;
static_assert(sizeof(model_state) == 4 * PAGE_COUNT + (2 + ROOT_COUNT) * FROZEN_MAX + 4 * READER_COUNT +
                                         2 * ROOT_COUNT + WRITER_COUNT + 2 * TREE_COUNT + 14,
              "model_state must have no padding");

#define MODEL_NAME       "delta_merge"
#define MODEL_MAX_ACTS   ACTION_COUNT
#define MODEL_MAX_STATES (1u << 21)
#include "state_search.h"

#define RULE_BROKEN(rule) (CN_MODEL_BROKEN == 1 || CN_MODEL_BROKEN == (rule))

static uint8_t expected_value(uint8_t snapshot, uint8_t key)
{
    switch (key) {
    case KEY_A: return snapshot >= 3 ? 3 : snapshot >= 2 ? 2 : 1;
    case KEY_C: return snapshot >= 2;
    case KEY_D: return snapshot < 2;
    default: return (uint8_t)(1 + (snapshot >= 2 ? 2 : 0) + (snapshot >= 3 ? 4 : 0));
    }
}

/* The transaction table answers first, then the KS_STATUS rows of the reader's own meta; an id found nowhere is
   aborted. */
static uint8_t committed_csn(const model_state *state, uint16_t meta_content, uint8_t writer)
{
    if (state->writer_state[writer] == WRITER_ACTIVE) return 0;
    return (meta_content >> writer) & 1u ? writer : 0;
}

/* Merged stream for A, C or D: the newest visible delta entry, else the base. Returns A's writer, or 1 when C or D
   is present, 0 when absent; lob_page names the large value of a present C. */
static uint8_t plain_value(const model_state *state, uint16_t meta, uint16_t delta, uint16_t base_plain,
                           uint8_t snapshot, uint8_t key, uint8_t *lob_page)
{
    *lob_page = NO_PAGE;
    for (int i = ENTRY_COUNT - 1; i >= 0; i--) {
        uint8_t csn = committed_csn(state, meta, delta_entry[i].writer);
        if (delta_entry[i].key != key || !((delta >> i) & 1u) || csn == 0 || csn > snapshot) continue;
        if (delta_entry[i].kind == ENTRY_TOMBSTONE) return 0;
        if (key == KEY_C) *lob_page = (uint8_t)((delta >> DELTA_LOB_SHIFT) & PAGE_ID_MASK);
        return key == KEY_A ? delta_entry[i].writer : 1;
    }
    if (key == KEY_A) return (uint8_t)(base_plain & BASE_A_MASK);
    uint16_t bit = key == KEY_C ? BASE_C_BIT : BASE_D_BIT;
    if (key == KEY_C && (base_plain & bit)) *lob_page = (uint8_t)((base_plain >> BASE_LOB_SHIFT) & PAGE_ID_MASK);
    return (base_plain & bit) != 0;
}

/* MERGE_SUM: the base sum plus every visible increment above its folded_csn. */
static uint8_t sum_value(const model_state *state, uint16_t meta, uint16_t delta, uint16_t base_sum, uint8_t snapshot)
{
    uint8_t sum = (uint8_t)(base_sum & SUM_MASK), folded_csn = (uint8_t)(base_sum >> FOLDED_SHIFT);
    for (int i = 0; i < ENTRY_COUNT; i++) {
        uint8_t csn = committed_csn(state, meta, delta_entry[i].writer);
        if (delta_entry[i].key == KEY_B && ((delta >> i) & 1u) && csn > folded_csn && csn <= snapshot)
            sum = (uint8_t)(sum + delta_entry[i].amount);
    }
    return sum;
}

static const char *page_reached(const model_state *state, uint8_t page_id)
{
    return state->page[page_id].status == PAGE_FREE ? "a snapshot reaches a released page" : NULL;
}

static const char *view_read(const model_state *state, const uint8_t *roots, uint8_t snapshot, uint8_t *values)
{
    for (int i = 0; i < ROOT_COUNT; i++) {
        const char *msg = roots[i] == NO_PAGE ? NULL : page_reached(state, roots[i]);
        if (msg) return msg;
    }
    /* A snapshot below the replacement resolves the name of the graph to the old instance G. */
    if (snapshot < GRAPH_REPLACED_CSN &&
        (roots[ROOT_GRAPH] == NO_PAGE || state->page[roots[ROOT_GRAPH]].content != GRAPH_ROWS))
        return "a reader that resolved graph G before its replacement finds G purged";
    uint16_t meta = state->page[roots[ROOT_META]].content, delta = state->page[roots[ROOT_DELTA]].content;
    for (int key = 0; key < PLAIN_KEY_COUNT; key++) {
        uint8_t lob_page;
        values[key] = plain_value(state, meta, delta, state->page[roots[ROOT_BASE_PLAIN]].content, snapshot,
                                  (uint8_t)key, &lob_page);
        if (lob_page == NO_PAGE) continue;
        const char *msg = page_reached(state, lob_page);
        if (msg) return msg;
        if (state->page[lob_page].content != LARGE_VALUE_WRITER) return "a large value reads the wrong bytes";
    }
    values[KEY_B] = sum_value(state, meta, delta, state->page[roots[ROOT_BASE_SUM]].content, snapshot);
    return NULL;
}

static const char *check_snapshot(const model_state *state, const uint8_t *roots, uint8_t snapshot,
                                  const char *wrong_value)
{
    uint8_t values[KEY_COUNT];
    const char *msg = view_read(state, roots, snapshot, values);
    if (msg) return msg;
    for (int key = 0; key < KEY_COUNT; key++)
        if (values[key] != expected_value(snapshot, (uint8_t)key)) return wrong_value;
    return NULL;
}

static uint8_t merge_horizon(const model_state *state)
{
    uint8_t horizon = state->published_csn;
    if (state->old_txn_scan_key != OLD_TXN_ENDED && OLD_TXN_SNAPSHOT < horizon) horizon = OLD_TXN_SNAPSHOT;
    for (int writer = 1; writer < WRITER_COUNT; writer++)
        if (state->writer_state[writer] == WRITER_ACTIVE && writer_snapshot[writer] < horizon)
            horizon = writer_snapshot[writer];
    return horizon;
}

static uint8_t page_alloc(model_state *state, uint16_t content)
{
    for (int i = 0; i < PAGE_COUNT; i++)
        if (state->page[i].status == PAGE_FREE) {
            state->page[i] = (page_slot){.status = PAGE_LIVE, .epoch = state->epoch, .content = content};
            return (uint8_t)i;
        }
    return NO_PAGE;
}

static void page_free(model_state *state, uint8_t page_id)
{
    state->page[page_id].status = PAGE_FREED;
    state->page[page_id].epoch = state->epoch;
}

/* Copy-on-write: a page written before the current epoch may be reached by a frozen view or a durable root. */
static uint8_t root_for_write(model_state *state, int root)
{
    uint8_t old_page = state->current_roots[root];
    if (state->page[old_page].epoch == state->epoch) return old_page;
    uint8_t new_page = page_alloc(state, state->page[old_page].content);
    if (new_page == NO_PAGE) return NO_PAGE;
    page_free(state, old_page);
    state->current_roots[root] = new_page;
    return new_page;
}

/* Freezes the current view where it stands, for the readers that hold it, and starts the next epoch. */
static const char *publish_view(model_state *state)
{
    uint8_t refs = 0;
    for (int i = 0; i < READER_COUNT; i++)
        refs += state->reader[i].phase == READER_ACTIVE && state->reader[i].view == VIEW_CURRENT;
    if (refs > 0) {
        int slot = 0;
        while (slot < FROZEN_MAX && state->frozen[slot].refs) slot++;
        if (slot == FROZEN_MAX) return "model sizing: no free view slot";
        state->frozen[slot].epoch = state->epoch;
        state->frozen[slot].refs = refs;
        memcpy(state->frozen[slot].roots, state->current_roots, ROOT_COUNT);
        for (int i = 0; i < READER_COUNT; i++)
            if (state->reader[i].phase == READER_ACTIVE && state->reader[i].view == VIEW_CURRENT)
                state->reader[i].view = (uint8_t)(slot + 1);
    }
    state->epoch++;
    return NULL;
}

/* Every splice and trim step moves fold_gen. The model keeps only whether it moved since the scan decoded a block. */
static void fold_gen_advance(model_state *state)
{
    if (state->scan_block != NO_BLOCK) state->scan_fold_moved = 1;
}

/* Writes the folded tree into pages of the step's staging owner, which no root reaches yet. */
static const char *drain_build(model_state *state)
{
    uint16_t meta = state->page[state->current_roots[ROOT_META]].content;
    uint16_t delta = state->page[state->current_roots[ROOT_DELTA]].content;
    uint8_t horizon = state->drain_horizon, lob_page;
    uint16_t content;
    if (state->drain_tree == TREE_PLAIN) {
        uint16_t base = state->page[state->current_roots[ROOT_BASE_PLAIN]].content;
        content = plain_value(state, meta, delta, base, horizon, KEY_A, &lob_page);
        if (plain_value(state, meta, delta, base, horizon, KEY_D, &lob_page)) content |= BASE_D_BIT;
        if (plain_value(state, meta, delta, base, horizon, KEY_C, &lob_page)) {
            /* A large value that stays in the base is copied into the step's own pages, and the old copy is freed. */
            uint8_t copy = page_alloc(state, LARGE_VALUE_WRITER);
            if (copy == NO_PAGE) return "model sizing: page pool exhausted";
            content = (uint16_t)(content | BASE_C_BIT | copy << BASE_LOB_SHIFT);
        }
    } else {
        uint16_t base = state->page[state->current_roots[ROOT_BASE_SUM]].content;
        content = (uint16_t)(sum_value(state, meta, delta, base, horizon) | horizon << FOLDED_SHIFT);
    }
    state->drain_staged = page_alloc(state, content);
    if (state->drain_staged == NO_PAGE) return "model sizing: page pool exhausted";
    /* Broken rule: the KS_DRAIN row is written before the splice, so a trim can remove versions the base lacks. */
    if (RULE_BROKEN(RULE_DRAIN_ROW_IN_SPLICE)) state->drain_row_horizon[state->drain_tree] = horizon;
    state->drain_phase = DRAIN_BUILT;
    return NULL;
}

static void drain_finish(model_state *state)
{
    state->drain_phase = DRAIN_IDLE;
    state->drain_tree = 0;
    state->drain_horizon = 0;
    state->drain_staged = NO_PAGE;
}

/* One edit: link the staged pages, free the replaced ones, write the KS_DRAIN row and publish the staging owner. */
static void drain_splice(model_state *state)
{
    int root = state->drain_tree == TREE_PLAIN ? ROOT_BASE_PLAIN : ROOT_BASE_SUM;
    uint8_t old_base = state->current_roots[root];
    uint16_t base = state->page[old_base].content;
    fold_gen_advance(state);
    if (root == ROOT_BASE_PLAIN && (base & BASE_C_BIT))
        page_free(state, (uint8_t)((base >> BASE_LOB_SHIFT) & PAGE_ID_MASK));
    page_free(state, old_base);
    state->current_roots[root] = state->drain_staged;
    if (!RULE_BROKEN(RULE_DRAIN_ROW_IN_SPLICE)) state->drain_row_horizon[state->drain_tree] = state->drain_horizon;
    /* Broken rule: the owner is published by a later edit, so a checkpoint can capture it unpublished but linked. */
    if (RULE_BROKEN(RULE_PUBLISH_IN_SPLICE)) {
        state->drain_phase = DRAIN_SPLICED;
        return;
    }
    drain_finish(state);
}

/* Removes the tree's delta entries committed at or before its drain horizon, and aborted ones, with their large
   values. */
static const char *trim(model_state *state, int tree)
{
    uint16_t meta = state->page[state->current_roots[ROOT_META]].content;
    uint8_t delta_page = root_for_write(state, ROOT_DELTA);
    if (delta_page == NO_PAGE) return "model sizing: page pool exhausted";
    fold_gen_advance(state);
    uint16_t delta = state->page[delta_page].content;
    for (int i = 0; i < ENTRY_COUNT; i++) {
        uint8_t writer = delta_entry[i].writer, csn = committed_csn(state, meta, writer);
        bool covered = csn != 0 && csn <= state->drain_row_horizon[tree];
        bool entry_tree_matches = (delta_entry[i].key == KEY_B) == (tree == TREE_SUM);
        if (!entry_tree_matches || !((delta >> i) & 1u)) continue;
        if (!covered && state->writer_state[writer] != WRITER_ABORTED) continue;
        delta = (uint16_t)(delta & ~(1u << i));
        if (i == LARGE_ENTRY) {
            page_free(state, (uint8_t)((delta >> DELTA_LOB_SHIFT) & PAGE_ID_MASK));
            delta &= DELTA_ENTRY_MASK;
        }
    }
    state->page[delta_page].content = delta;
    state->drain_row_horizon[tree] = 0;
    return NULL;
}

/* The scan of the old read-write transaction emits its next key from its decoded base block and a fresh read of the
 * delta. */
static const char *scan_emit(model_state *state)
{
    /* Broken rule: the scan ignores fold_gen and pairs a block decoded before a drain with a delta read after its
       trim. */
    if (state->scan_fold_moved && !RULE_BROKEN(RULE_SCAN_RESEEK))
        state->scan_block = (uint8_t)(state->page[state->current_roots[ROOT_BASE_PLAIN]].content & BASE_KEYS_MASK);
    state->scan_fold_moved = 0;
    uint8_t key = state->old_txn_scan_key, lob_page;
    uint8_t value = plain_value(state, state->page[state->current_roots[ROOT_META]].content,
                                state->page[state->current_roots[ROOT_DELTA]].content, state->scan_block,
                                OLD_TXN_SNAPSHOT, key, &lob_page);
    if (value != expected_value(OLD_TXN_SNAPSHOT, key))
        return "a read-write scan resumed after a drain reads a wrong value";
    if (++state->old_txn_scan_key == PLAIN_KEY_COUNT) state->scan_block = NO_BLOCK;
    return NULL;
}

static bool writer_has_delta_entry(const model_state *state, uint8_t writer)
{
    uint16_t delta = state->page[state->current_roots[ROOT_DELTA]].content;
    for (int i = 0; i < ENTRY_COUNT; i++)
        if (delta_entry[i].writer == writer && ((delta >> i) & 1u)) return true;
    return false;
}

static bool status_removable(const model_state *state, uint8_t writer)
{
    uint16_t meta = state->page[state->current_roots[ROOT_META]].content;
    if (writer == 0 || !((meta >> writer) & 1u) || writer_has_delta_entry(state, writer)) return false;
    /* Broken rule: the entry goes as soon as the delta no longer needs it, inside the outcome window. */
    return writer + OUTCOME_WINDOW <= state->checkpoint_csn || RULE_BROKEN(RULE_STATUS_WINDOW);
}

static bool release_allowed(const model_state *state, uint8_t page_id)
{
    if (state->page[page_id].status != PAGE_FREED) return false;
    for (int i = 0; i < READER_COUNT; i++)
        if (state->reader[i].inflight_page == page_id) return false;
    /* Broken rule: release ignores the root of the last checkpoint, which a crash recovers. */
    if (state->page[page_id].epoch > state->durable_epoch && !RULE_BROKEN(RULE_RELEASE_AFTER_ROOTS)) return false;
    for (int i = 0; i < FROZEN_MAX; i++)
        /* Broken rule: release ignores the referenced views, so a reader pinned to a frozen view loses its pages. */
        if (!RULE_BROKEN(RULE_RELEASE_AFTER_VIEWS) && state->frozen[i].refs &&
            state->frozen[i].epoch < state->page[page_id].epoch)
            return false;
    return true;
}

static bool reader_step_enabled(const model_state *state, int reader, int step)
{
    const reader_slot *slot = &state->reader[reader];
    switch (step) {
    case READER_START: return slot->phase == READER_IDLE;
    case READER_END: return slot->phase == READER_ACTIVE;
    case READER_READ_ISSUE: return slot->phase == READER_ACTIVE && slot->inflight_page == NO_PAGE;
    default: return slot->inflight_page != NO_PAGE;
    }
}

static bool action_enabled(const model_state *state, int act)
{
    if (act >= ACT_RELEASE) return release_allowed(state, (uint8_t)(act - ACT_RELEASE));
    if (act >= ACT_STATUS_REMOVE) return status_removable(state, (uint8_t)(act - ACT_STATUS_REMOVE));
    if (act >= ACT_TRIM) return state->drain_row_horizon[act - ACT_TRIM] != 0;
    if (act >= ACT_DRAIN_FREEZE) return state->drain_phase == DRAIN_IDLE && state->drain_steps < DRAIN_STEP_MAX;
    if (act >= ACT_READER)
        return reader_step_enabled(state, (act - ACT_READER) / READER_STEP_COUNT,
                                   (act - ACT_READER) % READER_STEP_COUNT);
    switch (act) {
    case ACT_W2_INSTALL: return state->writer_state[2] == WRITER_IDLE;
    case ACT_W2_COMMIT: return state->writer_state[2] == WRITER_ACTIVE;
    case ACT_W3_INSTALL: return state->writer_state[3] == WRITER_IDLE && state->writer_state[2] == WRITER_COMMITTED;
    case ACT_W3_COMMIT:
    case ACT_W3_ABORT: return state->writer_state[3] == WRITER_ACTIVE;
    case ACT_OLD_TXN_END: return state->old_txn_scan_key != OLD_TXN_ENDED;
    case ACT_SCAN_DECODE: return state->scan_block == NO_BLOCK && state->old_txn_scan_key < PLAIN_KEY_COUNT;
    case ACT_SCAN_EMIT: return state->scan_block != NO_BLOCK;
    case ACT_DRAIN_BUILD: return state->drain_phase == DRAIN_FROZEN;
    case ACT_DRAIN_SPLICE: return state->drain_phase == DRAIN_BUILT;
    case ACT_DRAIN_PUBLISH: return state->drain_phase == DRAIN_SPLICED;
    case ACT_PURGE:
        return state->scenario == SCENARIO_READERS && state->current_roots[ROOT_GRAPH] != NO_PAGE &&
               merge_horizon(state) > GRAPH_REPLACED_CSN;
    default: return state->scenario == SCENARIO_RECOVERY;
    }
}

static int model_acts(const model_state *state, uint32_t *acts)
{
    int n = 0;
    for (int act = 0; act < ACTION_COUNT; act++)
        if (action_enabled(state, act)) acts[n++] = (uint32_t)act;
    return n;
}

static const char *install(model_state *state, uint8_t writer)
{
    uint8_t delta_page = root_for_write(state, ROOT_DELTA);
    if (delta_page == NO_PAGE) return "model sizing: page pool exhausted";
    uint16_t added = 0;
    for (int i = 0; i < ENTRY_COUNT; i++)
        if (delta_entry[i].writer == writer) added = (uint16_t)(added | 1u << i);
    /* Replay finds the large value already installed when the checkpoint captured its entry. */
    if ((added & (1u << LARGE_ENTRY)) && !((state->page[delta_page].content >> LARGE_ENTRY) & 1u)) {
        uint8_t lob = page_alloc(state, LARGE_VALUE_WRITER);
        if (lob == NO_PAGE) return "model sizing: page pool exhausted";
        added = (uint16_t)(added | lob << DELTA_LOB_SHIFT);
    }
    state->page[delta_page].content |= added;
    state->writer_state[writer] = WRITER_ACTIVE;
    return NULL;
}

/* The KS_STATUS insert and the publication happen together, and the writer leaves the transaction table at once. */
static const char *commit(model_state *state, uint8_t writer)
{
    uint8_t meta_page = root_for_write(state, ROOT_META);
    if (meta_page == NO_PAGE) return "model sizing: page pool exhausted";
    state->page[meta_page].content |= (uint16_t)(1u << writer);
    state->writer_state[writer] = WRITER_COMMITTED;
    state->published_csn = writer;
    return NULL;
}

static const char *remove_status(model_state *state, uint8_t writer)
{
    uint8_t meta_page = root_for_write(state, ROOT_META);
    if (meta_page == NO_PAGE) return "model sizing: page pool exhausted";
    state->page[meta_page].content &= (uint16_t)~(1u << writer);
    return NULL;
}

/* Captures the root, then publishes a new view in the next epoch. */
static const char *checkpoint(model_state *state)
{
    memcpy(state->durable_roots, state->current_roots, ROOT_COUNT);
    memcpy(state->durable_drain_row_horizon, state->drain_row_horizon, TREE_COUNT);
    state->durable_epoch = state->epoch;
    state->checkpoint_csn = state->published_csn;
    state->durable_staged = state->drain_staged;
    return publish_view(state);
}

/* Runs once M passes the replacement, so no later snapshot resolves G; ends by committing the removal of G's catalog
   tombstone on the checkpoint path. */
static const char *purge(model_state *state)
{
    /* Broken rule: purge reads M without freezing the view, so it frees a page that a pinned reader still reads. */
    const char *msg = RULE_BROKEN(RULE_PURGE_FREEZES) ? NULL : publish_view(state);
    if (msg) return msg;
    page_free(state, state->current_roots[ROOT_GRAPH]);
    state->current_roots[ROOT_GRAPH] = NO_PAGE;
    return checkpoint(state);
}

static const char *reader_step(model_state *state, int reader, int step)
{
    reader_slot *slot = &state->reader[reader];
    switch (step) {
    case READER_START:
        *slot = (reader_slot){READER_ACTIVE, state->published_csn, VIEW_CURRENT, slot->inflight_page};
        break;
    case READER_END:
        if (slot->view != VIEW_CURRENT && --state->frozen[slot->view - 1].refs == 0)
            state->frozen[slot->view - 1] = (frozen_view){0};
        /* The read of an ended reader stays in flight until the worker collects it. */
        *slot = (reader_slot){READER_ENDED, 0, VIEW_CURRENT, slot->inflight_page};
        break;
    case READER_READ_ISSUE:
        slot->inflight_page = slot->view == VIEW_CURRENT ? state->current_roots[ROOT_DELTA]
                                                         : state->frozen[slot->view - 1].roots[ROOT_DELTA];
        break;
    default: slot->inflight_page = NO_PAGE; break;
    }
    return NULL;
}

enum page_kind { KIND_PLAIN, KIND_DELTA, KIND_BASE_PLAIN };

typedef struct {
    uint8_t new_id[PAGE_COUNT], kind[PAGE_COUNT], count;
} page_renaming;

static void rename_one(page_renaming *renaming, uint8_t page_id, uint8_t kind)
{
    if (page_id == NO_PAGE || renaming->new_id[page_id] != NO_PAGE) return;
    renaming->new_id[page_id] = renaming->count++;
    renaming->kind[page_id] = kind;
}

/* Page, then large value it names. */
static void rename_page(page_renaming *renaming, const model_state *state, uint8_t page_id, uint8_t kind)
{
    rename_one(renaming, page_id, kind);
    if (page_id == NO_PAGE) return;
    uint16_t content = state->page[page_id].content;
    if (kind == KIND_DELTA && ((content >> LARGE_ENTRY) & 1u))
        rename_one(renaming, (uint8_t)((content >> DELTA_LOB_SHIFT) & PAGE_ID_MASK), KIND_PLAIN);
    if (kind == KIND_BASE_PLAIN && (content & BASE_C_BIT))
        rename_one(renaming, (uint8_t)((content >> BASE_LOB_SHIFT) & PAGE_ID_MASK), KIND_PLAIN);
}

static void rename_roots(page_renaming *renaming, const model_state *state, const uint8_t *roots)
{
    static const uint8_t root_kind[ROOT_COUNT] = {KIND_PLAIN, KIND_DELTA, KIND_BASE_PLAIN, KIND_PLAIN, KIND_PLAIN};
    for (int i = 0; i < ROOT_COUNT; i++) rename_page(renaming, state, roots[i], root_kind[i]);
}

static void apply_renaming(const page_renaming *renaming, uint8_t *page_id)
{
    if (*page_id != NO_PAGE) *page_id = renaming->new_id[*page_id];
}

/* Epochs matter only by their order, so they are numbered densely from 1. 0 still means "written before this epoch". */
static void canonicalize_epochs(model_state *state)
{
    bool used[UINT8_MAX + 1] = {false};
    uint8_t rank[UINT8_MAX + 1], n = 0;
    used[state->epoch] = used[state->durable_epoch] = true;
    for (int i = 0; i < FROZEN_MAX; i++)
        if (state->frozen[i].refs) used[state->frozen[i].epoch] = true;
    for (int i = 0; i < PAGE_COUNT; i++) used[state->page[i].epoch] = true;
    for (int value = 0; value <= UINT8_MAX; value++) {
        n = (uint8_t)(n + (value != 0 && used[value]));
        rank[value] = n;
    }
    state->epoch = rank[state->epoch];
    state->durable_epoch = rank[state->durable_epoch];
    for (int i = 0; i < FROZEN_MAX; i++) state->frozen[i].epoch = rank[state->frozen[i].epoch];
    for (int i = 0; i < PAGE_COUNT; i++) state->page[i].epoch = rank[state->page[i].epoch];
}

/* Page ids carry no meaning, so states that differ only by them are one state: number pages in the order the
   current view, frozen views, the durable root, staged runs and reads in flight reach them. A freed page nothing
   reaches is dropped as if released: no one can read it again, so only the release of a reachable page can go
   wrong. A live page's write epoch matters only as "written in this epoch", the test for an in-place change. */
static void canonicalize_pages(model_state *state)
{
    page_renaming renaming = {0};
    memset(renaming.new_id, NO_PAGE, sizeof renaming.new_id);
    rename_roots(&renaming, state, state->current_roots);
    for (int i = 0; i < FROZEN_MAX; i++)
        if (state->frozen[i].refs) rename_roots(&renaming, state, state->frozen[i].roots);
    rename_roots(&renaming, state, state->durable_roots);
    rename_page(&renaming, state, state->drain_staged, state->drain_tree == TREE_PLAIN ? KIND_BASE_PLAIN : KIND_PLAIN);
    rename_page(&renaming, state, state->durable_staged, KIND_PLAIN);
    for (int i = 0; i < READER_COUNT; i++) rename_page(&renaming, state, state->reader[i].inflight_page, KIND_PLAIN);
    page_slot renamed[PAGE_COUNT];
    memset(renamed, 0, sizeof renamed);
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (renaming.new_id[i] == NO_PAGE) continue;
        page_slot page = state->page[i];
        uint16_t content = page.content;
        if (renaming.kind[i] == KIND_DELTA && ((content >> LARGE_ENTRY) & 1u))
            content = (uint16_t)((content & DELTA_ENTRY_MASK) |
                                 renaming.new_id[(content >> DELTA_LOB_SHIFT) & PAGE_ID_MASK] << DELTA_LOB_SHIFT);
        if (renaming.kind[i] == KIND_BASE_PLAIN && (content & BASE_C_BIT))
            content = (uint16_t)((content & BASE_KEYS_MASK) |
                                 renaming.new_id[(content >> BASE_LOB_SHIFT) & PAGE_ID_MASK] << BASE_LOB_SHIFT);
        page.content = content;
        if (page.status == PAGE_LIVE && page.epoch != state->epoch) page.epoch = 0;
        renamed[renaming.new_id[i]] = page;
    }
    memcpy(state->page, renamed, sizeof renamed);
    for (int i = 0; i < ROOT_COUNT; i++) {
        apply_renaming(&renaming, &state->current_roots[i]);
        apply_renaming(&renaming, &state->durable_roots[i]);
        for (int j = 0; j < FROZEN_MAX; j++)
            if (state->frozen[j].refs) apply_renaming(&renaming, &state->frozen[j].roots[i]);
    }
    apply_renaming(&renaming, &state->drain_staged);
    apply_renaming(&renaming, &state->durable_staged);
    for (int i = 0; i < READER_COUNT; i++) apply_renaming(&renaming, &state->reader[i].inflight_page);
    canonicalize_epochs(state);
}

/* Recovery: the last checkpoint's image with its unpublished staged runs reclaimed, then the logged commits after
   it replayed, then a new root written. Views, readers and transactions in progress are gone. */
static const char *crash(model_state *state)
{
    page_renaming durable = {0};
    memset(durable.new_id, NO_PAGE, sizeof durable.new_id);
    rename_roots(&durable, state, state->durable_roots);
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (durable.new_id[i] == NO_PAGE) {
            state->page[i] = (page_slot){0};
            continue;
        }
        if (state->page[i].status == PAGE_FREE) return "after a crash, the recovered root reaches a released page";
        state->page[i].status = PAGE_LIVE;
        state->page[i].epoch = 0;
    }
    if (state->durable_staged != NO_PAGE) state->page[state->durable_staged] = (page_slot){0};
    memcpy(state->current_roots, state->durable_roots, ROOT_COUNT);
    memcpy(state->drain_row_horizon, state->durable_drain_row_horizon, TREE_COUNT);
    memset(state->frozen, 0, sizeof state->frozen);
    for (int i = 0; i < READER_COUNT; i++) state->reader[i] = (reader_slot){READER_IDLE, 0, VIEW_CURRENT, NO_PAGE};
    for (int writer = 1; writer < WRITER_COUNT; writer++)
        if (state->writer_state[writer] == WRITER_ACTIVE) state->writer_state[writer] = WRITER_ABORTED;
    state->old_txn_scan_key = OLD_TXN_ENDED;
    state->scan_block = NO_BLOCK;
    state->scan_fold_moved = 0;
    drain_finish(state);
    state->durable_staged = NO_PAGE;
    state->epoch = (uint8_t)(state->durable_epoch + 1);
    for (int writer = state->checkpoint_csn + 1, last_csn = state->published_csn; writer <= last_csn; writer++) {
        const char *msg = install(state, (uint8_t)writer);
        if (!msg) msg = commit(state, (uint8_t)writer);
        if (msg) return msg;
    }
    const char *lost = "after a crash, a committed version is lost";
    const char *msg = check_snapshot(state, state->current_roots, state->published_csn, lost);
    if (msg) return msg == lost ? lost : "after a crash, the recovered root reaches a released page";
    return checkpoint(state);
}

static const char *apply_action(const model_state *state, int act, model_state *next)
{
    *next = *state;
    if (act >= ACT_RELEASE) {
        next->page[act - ACT_RELEASE] = (page_slot){0};
        return NULL;
    }
    if (act >= ACT_STATUS_REMOVE) return remove_status(next, (uint8_t)(act - ACT_STATUS_REMOVE));
    if (act >= ACT_TRIM) return trim(next, act - ACT_TRIM);
    if (act >= ACT_DRAIN_FREEZE) {
        next->drain_phase = DRAIN_FROZEN;
        next->drain_tree = (uint8_t)(act - ACT_DRAIN_FREEZE);
        next->drain_horizon = merge_horizon(next);
        next->drain_steps++;
        return publish_view(next);
    }
    if (act >= ACT_READER)
        return reader_step(next, (act - ACT_READER) / READER_STEP_COUNT, (act - ACT_READER) % READER_STEP_COUNT);
    switch (act) {
    case ACT_W2_INSTALL: return install(next, 2);
    case ACT_W2_COMMIT: return commit(next, 2);
    case ACT_W3_INSTALL: return install(next, 3);
    case ACT_W3_COMMIT: {
        const char *msg = commit(next, 3);
        return msg || next->scenario != SCENARIO_RECOVERY ? msg : checkpoint(next);
    }
    case ACT_W3_ABORT: next->writer_state[3] = WRITER_ABORTED; return NULL;
    case ACT_OLD_TXN_END:
        next->old_txn_scan_key = OLD_TXN_ENDED;
        next->scan_block = NO_BLOCK;
        next->scan_fold_moved = 0;
        return NULL;
    case ACT_SCAN_DECODE:
        next->scan_block = (uint8_t)(next->page[next->current_roots[ROOT_BASE_PLAIN]].content & BASE_KEYS_MASK);
        return NULL;
    case ACT_SCAN_EMIT: return scan_emit(next);
    case ACT_DRAIN_BUILD: {
        /* Only a checkpoint can tell the staged output from the spliced one, and only the recovery scenario crashes. */
        const char *msg = drain_build(next);
        if (!msg && next->scenario != SCENARIO_RECOVERY) drain_splice(next);
        return msg;
    }
    case ACT_DRAIN_SPLICE: drain_splice(next); return NULL;
    case ACT_DRAIN_PUBLISH: drain_finish(next); return NULL;
    case ACT_PURGE: return purge(next);
    default: return crash(next);
    }
}

static const char *model_apply(const model_state *state, uint32_t act_id, model_state *next)
{
    const char *msg = apply_action(state, (int)act_id, next);
    canonicalize_pages(next);
    return msg;
}

/* outcome_floor_txn: one above the largest committed id, up to last_csn, whose entry the meta no longer holds. */
static uint8_t outcome_floor(const model_state *state, uint16_t meta, uint8_t last_csn)
{
    uint8_t floor = 1;
    for (int writer = 1; writer <= last_csn; writer++)
        if (state->writer_state[writer] == WRITER_COMMITTED && !((meta >> writer) & 1u)) floor = (uint8_t)(writer + 1);
    return floor;
}

/* cn_commit_outcome on the current meta: an entry answers committed, else the floor splits not committed from
   expired. */
static const char *outcome_check(const model_state *state)
{
    uint16_t meta = state->page[state->current_roots[ROOT_META]].content;
    /* The floor moves when an entry is removed: an id at or above it with no entry answers not committed. Every
       active write transaction's id is above it, as a removable entry has csn <= M. Broken rule: only a checkpoint
       raises the floor, to what its image removed. */
    uint8_t floor =
        RULE_BROKEN(RULE_FLOOR_BEFORE_REMOVAL)
            ? outcome_floor(state, state->page[state->durable_roots[ROOT_META]].content, state->checkpoint_csn)
            : outcome_floor(state, meta, state->published_csn);
    for (int writer = 1; writer < WRITER_COUNT; writer++) {
        if (state->writer_state[writer] != WRITER_COMMITTED || ((meta >> writer) & 1u)) continue;
        if (writer >= floor) return "the outcome of a committed transaction answers not committed";
        if (writer + OUTCOME_WINDOW > state->checkpoint_csn)
            return "a commit inside the outcome window answers expired";
    }
    return NULL;
}

static const char *model_check(const model_state *state, const uint32_t *, int)
{
    for (int i = 0; i < READER_COUNT; i++) {
        const reader_slot *slot = &state->reader[i];
        if (slot->inflight_page != NO_PAGE && state->page[slot->inflight_page].status == PAGE_FREE)
            return "a page is released with a read in flight";
        if (slot->phase != READER_ACTIVE) continue;
        const char *msg = slot->view == VIEW_CURRENT
                              ? check_snapshot(state, state->current_roots, slot->snapshot,
                                               "a read-only reader on the current view reads a wrong value")
                              : check_snapshot(state, state->frozen[slot->view - 1].roots, slot->snapshot,
                                               "a read-only reader on a frozen view reads a wrong value");
        if (msg) return msg;
    }
    if (state->old_txn_scan_key != OLD_TXN_ENDED) {
        const char *msg = check_snapshot(state, state->current_roots, OLD_TXN_SNAPSHOT,
                                         "the old read-write transaction reads a wrong value");
        if (msg) return msg;
    }
    return outcome_check(state);
}

static void model_print(const model_state *before, uint32_t act_id)
{
    static const char *const fixed_name[ACT_READER] = {
        "W2 installs A=2, C=large value, D tombstone, B+=2 and a replacement of graph G",
        "W2 commits at csn 2",
        "W3 begins at S=2 and installs A=3, B+=4",
        "W3 commits at csn 3 (on the checkpoint path in the recovery scenario)",
        "W3 aborts",
        "the old read-write transaction (S=1) ends",
        "the old read-write transaction's scan decodes the base block",
        "the scan reads the delta and emits its next key",
        "drain writes its output into staged pages",
        "drain splices its output into the base tree",
        "drain publishes its staging owner",
        "purge freezes the view, frees graph G and commits on the checkpoint path",
        "crash, then recovery from the last checkpoint and the log",
    };
    static const char *const reader_name[READER_STEP_COUNT] = {
        "starts and pins the current view",
        "ends and unpins its view",
        "issues a read of its view's delta page",
        "has its read collected",
    };
    static const char *const tree_name[TREE_COUNT] = {"plain", "MERGE_SUM"};
    int act = (int)act_id;
    if (act >= ACT_RELEASE)
        printf("release freed page %d (freed in epoch %u)", act - ACT_RELEASE, before->page[act - ACT_RELEASE].epoch);
    else if (act >= ACT_STATUS_REMOVE)
        printf("remove the KS_STATUS entry of W%d", act - ACT_STATUS_REMOVE);
    else if (act >= ACT_TRIM)
        printf("trim the %s tree's delta entries up to csn %u", tree_name[act - ACT_TRIM],
               before->drain_row_horizon[act - ACT_TRIM]);
    else if (act >= ACT_DRAIN_FREEZE)
        printf("drain of the %s tree freezes epoch %u, horizon %u", tree_name[act - ACT_DRAIN_FREEZE], before->epoch,
               merge_horizon(before));
    else if (act >= ACT_READER)
        printf("reader R%d %s", (act - ACT_READER) / READER_STEP_COUNT + 1,
               reader_name[(act - ACT_READER) % READER_STEP_COUNT]);
    else
        printf("%s", fixed_name[act]);
}

int main(void)
{
    static const char *const scenario_name[SCENARIO_COUNT] = {
        "checkpoints and crashes",
        "a read-write scan across drains",
        "readers on frozen views and a purge",
    };
    uint32_t total = 0;
    for (int scenario = 0; scenario < SCENARIO_COUNT; scenario++) {
        /* W1 committed at csn 1 in an earlier epoch and was checkpointed, the base trees are empty and graph G has
           its own base tree. Reader R1 is pinned at S=1 and R2 is to come in the readers' scenario, and only after a
           crash in the recovery one; only the scan's scenario has the old transaction scan. */
        model_state init;
        memset(&init, 0, sizeof init);
        init.page[ROOT_META] = (page_slot){PAGE_LIVE, 0, 1u << 1};
        init.page[ROOT_DELTA] = (page_slot){PAGE_LIVE, 0, 0x7};
        init.page[ROOT_BASE_PLAIN] = (page_slot){PAGE_LIVE, 0, 0};
        init.page[ROOT_BASE_SUM] = (page_slot){PAGE_LIVE, 0, 0};
        init.page[ROOT_GRAPH] = (page_slot){PAGE_LIVE, 0, GRAPH_ROWS};
        for (int i = 0; i < ROOT_COUNT; i++) init.current_roots[i] = init.durable_roots[i] = (uint8_t)i;
        init.writer_state[1] = WRITER_COMMITTED;
        bool readers = scenario == SCENARIO_READERS;
        init.reader[0] = (reader_slot){readers ? READER_ACTIVE : READER_ENDED, 1, VIEW_CURRENT, NO_PAGE};
        init.reader[1] = (reader_slot){readers ? READER_IDLE : READER_ENDED, 0, VIEW_CURRENT, NO_PAGE};
        init.epoch = 2;
        init.durable_epoch = 1;
        init.published_csn = init.checkpoint_csn = 1;
        init.drain_staged = init.durable_staged = NO_PAGE;
        init.scan_block = NO_BLOCK;
        init.old_txn_scan_key = scenario == SCENARIO_SCAN ? KEY_A : PLAIN_KEY_COUNT;
        init.scenario = (uint8_t)scenario;
        canonicalize_pages(&init);
        uint32_t explored = 0;
        int result = search_run(&init, &explored);
        if (result != 0) return result;
        printf("delta_merge, %s: %u states explored, no violation\n", scenario_name[scenario], explored);
        total += explored;
    }
    printf("delta_merge: %u states explored in all, no violation\n", total);
    return 0;
}
