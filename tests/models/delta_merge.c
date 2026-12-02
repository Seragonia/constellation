/* Drain, trim and page release of two base trees and the delta, against readers pinned to frozen views. */
#include <stdbool.h>
#include <stdint.h>

enum key { KEY_A, KEY_C, KEY_D, KEY_B };
enum entry_kind { ENTRY_PUT, ENTRY_TOMBSTONE, ENTRY_ADD };
enum tree { TREE_PLAIN, TREE_SUM, TREE_COUNT };
enum root { ROOT_META, ROOT_DELTA, ROOT_BASE_PLAIN, ROOT_BASE_SUM, ROOT_COUNT };
enum page_status { PAGE_FREE, PAGE_LIVE, PAGE_FREED };
enum writer_state { WRITER_IDLE, WRITER_ACTIVE, WRITER_COMMITTED, WRITER_ABORTED };
enum reader_phase { READER_IDLE, READER_ACTIVE, READER_ENDED };
enum reader_step { READER_START, READER_END, READER_READ_ISSUE, READER_READ_COMPLETE, READER_STEP_COUNT };

enum {
    WRITER_COUNT = 4, /* writer w commits with csn w; index 0 is unused */
    READER_COUNT = 2,
    FROZEN_MAX = 2,
    PAGE_COUNT = 16,
    DRAIN_STEP_MAX = 2,
    OLD_TXN_SNAPSHOT = 1,
    NO_PAGE = 0xff,
    NO_DRAIN = 0xff,
    VIEW_CURRENT = 0,
    LARGE_VALUE_WRITER = 2,
    ENTRY_COUNT = 9,
    LARGE_ENTRY = 4,
    DELTA_ENTRY_MASK = 0x1ff,
    DELTA_LOB_SHIFT = 9,
    BASE_A_MASK = 0x3,
    BASE_C_BIT = 0x4,
    BASE_D_BIT = 0x8,
    BASE_LOB_SHIFT = 4,
    SUM_MASK = 0x7,
    FOLDED_SHIFT = 3,
    PAGE_ID_MASK = 0xf,
};

/* W1 is committed at csn 1 before the run; W2 inserts C (a large value), updates A, deletes D at csn 2; W3 updates
   A inside the drained range during a drain. B is a MERGE_SUM key with one increment per writer. */
static const struct {
    uint8_t writer, key, kind, amount;
} delta_entry[ENTRY_COUNT] = {
    {1, KEY_A, ENTRY_PUT, 0}, {1, KEY_D, ENTRY_PUT, 0}, {1, KEY_B, ENTRY_ADD, 1},
    {2, KEY_A, ENTRY_PUT, 0}, {2, KEY_C, ENTRY_PUT, 0}, {2, KEY_D, ENTRY_TOMBSTONE, 0},
    {2, KEY_B, ENTRY_ADD, 2}, {3, KEY_A, ENTRY_PUT, 0}, {3, KEY_B, ENTRY_ADD, 4},
};

/* The snapshot each read-write writer holds in the snapshot table while active. */
static const uint8_t writer_snapshot[WRITER_COUNT] = {0, 0, 1, 2};

enum action {
    ACT_W2_INSTALL,
    ACT_W2_COMMIT,
    ACT_W3_INSTALL,
    ACT_W3_COMMIT,
    ACT_W3_ABORT,
    ACT_OLD_TXN_END,
    ACT_READER,
    ACT_DRAIN_FREEZE = ACT_READER + READER_COUNT * READER_STEP_COUNT,
    ACT_DRAIN_SPLICE = ACT_DRAIN_FREEZE + TREE_COUNT,
    ACT_TRIM,
    ACT_STATUS_REMOVE = ACT_TRIM + TREE_COUNT, /* + writer id */
    ACT_RELEASE = ACT_STATUS_REMOVE + WRITER_COUNT,
    ACTION_COUNT = ACT_RELEASE + PAGE_COUNT,
};

/* epoch is the write epoch of a live page and the free epoch of a freed one; content stays until release. */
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

typedef struct {
    page_slot page[PAGE_COUNT];
    frozen_view frozen[FROZEN_MAX];
    reader_slot reader[READER_COUNT];
    uint8_t current_roots[ROOT_COUNT];
    uint8_t writer_state[WRITER_COUNT];
    uint8_t drain_row_horizon[TREE_COUNT]; /* the KS_DRAIN row of each tree, 0 when none */
    uint8_t epoch, published_csn, old_txn_active, drain_steps, drain_tree, drain_horizon;
} model_state;
static_assert(sizeof(model_state) ==
                  4 * PAGE_COUNT + 6 * FROZEN_MAX + 4 * READER_COUNT + ROOT_COUNT + WRITER_COUNT + TREE_COUNT + 6,
              "model_state must have no padding");

#define MODEL_NAME       "delta_merge"
#define MODEL_MAX_ACTS   ACTION_COUNT
#define MODEL_MAX_STATES (1u << 20)
#include "state_search.h"

typedef struct {
    uint8_t a_writer, b_sum;
    bool c_present, d_present;
} key_values;

static key_values expected_values(uint8_t snapshot)
{
    return (key_values){
        .a_writer = snapshot >= 3   ? 3
                    : snapshot >= 2 ? 2
                                    : 1,
        .b_sum = (uint8_t)(1 + (snapshot >= 2 ? 2 : 0) + (snapshot >= 3 ? 4 : 0)),
        .c_present = snapshot >= 2,
        .d_present = snapshot < 2,
    };
}

static uint8_t entry_tree(int entry)
{
    return delta_entry[entry].key == KEY_B ? TREE_SUM : TREE_PLAIN;
}

/* The transaction table answers first, then the KS_STATUS rows of the reader's own meta; an id found nowhere is
   aborted. */
static uint8_t committed_csn(const model_state *state, uint16_t meta_content, uint8_t writer)
{
    if (state->writer_state[writer] == WRITER_ACTIVE) return 0;
    return (meta_content >> writer) & 1u ? writer : 0;
}

static const char *page_reached(const model_state *state, uint8_t page_id)
{
    return state->page[page_id].status == PAGE_FREE ? "a snapshot reaches a released page" : NULL;
}

static const char *read_large_value(const model_state *state, uint8_t page_id)
{
    const char *msg = page_reached(state, page_id);
    if (msg) return msg;
    return state->page[page_id].content == LARGE_VALUE_WRITER ? NULL : "a large value reads the wrong bytes";
}

/* The merged stream: newest visible delta entry, else the base; a sum adds visible increments above folded_csn. */
static const char *view_read(const model_state *state, const uint8_t *roots, uint8_t snapshot, key_values *out)
{
    for (int i = 0; i < ROOT_COUNT; i++) {
        const char *msg = page_reached(state, roots[i]);
        if (msg) return msg;
    }
    uint16_t meta = state->page[roots[ROOT_META]].content, delta = state->page[roots[ROOT_DELTA]].content;
    uint16_t base_plain = state->page[roots[ROOT_BASE_PLAIN]].content;
    uint16_t base_sum = state->page[roots[ROOT_BASE_SUM]].content;
    bool decided[KEY_B] = {false, false, false};
    uint8_t folded_csn = (uint8_t)(base_sum >> FOLDED_SHIFT);
    *out = (key_values){.b_sum = (uint8_t)(base_sum & SUM_MASK)};
    for (int i = ENTRY_COUNT - 1; i >= 0; i--) {
        uint8_t key = delta_entry[i].key, csn = committed_csn(state, meta, delta_entry[i].writer);
        if (!((delta >> i) & 1u) || csn == 0 || csn > snapshot) continue;
        if (key == KEY_B) {
            if (csn > folded_csn) out->b_sum = (uint8_t)(out->b_sum + delta_entry[i].amount);
            continue;
        }
        if (decided[key]) continue;
        decided[key] = true;
        bool present = delta_entry[i].kind == ENTRY_PUT;
        if (key == KEY_A) out->a_writer = present ? delta_entry[i].writer : 0;
        if (key == KEY_D) out->d_present = present;
        if (key == KEY_C && present) {
            const char *msg = read_large_value(state, (uint8_t)((delta >> DELTA_LOB_SHIFT) & PAGE_ID_MASK));
            if (msg) return msg;
        }
        if (key == KEY_C) out->c_present = present;
    }
    if (!decided[KEY_A]) out->a_writer = (uint8_t)(base_plain & BASE_A_MASK);
    if (!decided[KEY_D]) out->d_present = base_plain & BASE_D_BIT;
    if (!decided[KEY_C] && (base_plain & BASE_C_BIT)) {
        const char *msg = read_large_value(state, (uint8_t)((base_plain >> BASE_LOB_SHIFT) & PAGE_ID_MASK));
        if (msg) return msg;
        out->c_present = true;
    }
    return NULL;
}

static const char *check_snapshot(const model_state *state, const uint8_t *roots, uint8_t snapshot,
                                  const char *wrong_value)
{
    key_values got, want = expected_values(snapshot);
    const char *msg = view_read(state, roots, snapshot, &got);
    if (msg) return msg;
    if (got.a_writer != want.a_writer || got.b_sum != want.b_sum || got.c_present != want.c_present ||
        got.d_present != want.d_present)
        return wrong_value;
    return NULL;
}

static uint8_t merge_horizon(const model_state *state)
{
    uint8_t horizon = state->published_csn;
    if (state->old_txn_active && OLD_TXN_SNAPSHOT < horizon) horizon = OLD_TXN_SNAPSHOT;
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

/* Copy-on-write: a page written before the current epoch may be reached by a frozen view. */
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

/* Freezes the current view where it stands for the readers that hold it and starts the next epoch. */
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

static const char *drain_splice_plain(model_state *state)
{
    uint16_t meta = state->page[state->current_roots[ROOT_META]].content;
    uint16_t delta = state->page[state->current_roots[ROOT_DELTA]].content;
    uint8_t old_base = state->current_roots[ROOT_BASE_PLAIN];
    uint16_t base = state->page[old_base].content;
    bool decided[KEY_B] = {false, false, false};
    uint16_t folded = base & (BASE_A_MASK | BASE_C_BIT | BASE_D_BIT);
    for (int i = ENTRY_COUNT - 1; i >= 0; i--) {
        uint8_t key = delta_entry[i].key, csn = committed_csn(state, meta, delta_entry[i].writer);
        if (key == KEY_B || decided[key] || !((delta >> i) & 1u) || csn == 0 || csn > state->drain_horizon) continue;
        decided[key] = true;
        bool present = delta_entry[i].kind == ENTRY_PUT;
        uint16_t bits = key == KEY_A ? (present ? delta_entry[i].writer : 0) : key == KEY_C ? BASE_C_BIT : BASE_D_BIT;
        uint16_t mask = key == KEY_A ? BASE_A_MASK : bits;
        folded = (uint16_t)((folded & ~mask) | (present ? bits : 0));
    }
    /* A large value that stays in the base is copied into the new leaves' own pages; the old copy is freed. */
    if (folded & BASE_C_BIT) {
        uint8_t lob = page_alloc(state, LARGE_VALUE_WRITER);
        if (lob == NO_PAGE) return "model sizing: page pool exhausted";
        folded = (uint16_t)(folded | lob << BASE_LOB_SHIFT);
    }
    uint8_t new_base = page_alloc(state, folded);
    if (new_base == NO_PAGE) return "model sizing: page pool exhausted";
    if (base & BASE_C_BIT) page_free(state, (uint8_t)((base >> BASE_LOB_SHIFT) & PAGE_ID_MASK));
    page_free(state, old_base);
    state->current_roots[ROOT_BASE_PLAIN] = new_base;
    return NULL;
}

static const char *drain_splice_sum(model_state *state)
{
    uint16_t meta = state->page[state->current_roots[ROOT_META]].content;
    uint16_t delta = state->page[state->current_roots[ROOT_DELTA]].content;
    uint8_t old_base = state->current_roots[ROOT_BASE_SUM];
    uint16_t base = state->page[old_base].content;
    uint8_t sum = (uint8_t)(base & SUM_MASK), folded_csn = (uint8_t)(base >> FOLDED_SHIFT);
    for (int i = 0; i < ENTRY_COUNT; i++) {
        uint8_t csn = committed_csn(state, meta, delta_entry[i].writer);
        if (delta_entry[i].key == KEY_B && ((delta >> i) & 1u) && csn > folded_csn && csn <= state->drain_horizon)
            sum = (uint8_t)(sum + delta_entry[i].amount);
    }
    uint8_t new_base = page_alloc(state, (uint16_t)(sum | state->drain_horizon << FOLDED_SHIFT));
    if (new_base == NO_PAGE) return "model sizing: page pool exhausted";
    page_free(state, old_base);
    state->current_roots[ROOT_BASE_SUM] = new_base;
    return NULL;
}

/* Removes the tree's delta entries committed at or before its drain horizon, and aborted ones, with their large
   values. */
static const char *trim(model_state *state, int tree)
{
    uint16_t meta = state->page[state->current_roots[ROOT_META]].content;
    uint8_t delta_page = root_for_write(state, ROOT_DELTA);
    if (delta_page == NO_PAGE) return "model sizing: page pool exhausted";
    uint16_t delta = state->page[delta_page].content;
    for (int i = 0; i < ENTRY_COUNT; i++) {
        uint8_t writer = delta_entry[i].writer, csn = committed_csn(state, meta, writer);
        bool covered = csn != 0 && csn <= state->drain_row_horizon[tree];
        if (entry_tree(i) != tree || !((delta >> i) & 1u)) continue;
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

static bool writer_has_delta_entry(const model_state *state, uint8_t writer)
{
    uint16_t delta = state->page[state->current_roots[ROOT_DELTA]].content;
    for (int i = 0; i < ENTRY_COUNT; i++)
        if (delta_entry[i].writer == writer && ((delta >> i) & 1u)) return true;
    return false;
}

static bool release_allowed(const model_state *state, uint8_t page_id)
{
    if (state->page[page_id].status != PAGE_FREED) return false;
    for (int i = 0; i < READER_COUNT; i++)
        if (state->reader[i].inflight_page == page_id) return false;
    for (int i = 0; i < FROZEN_MAX; i++)
        /* Broken rule: release ignores the referenced views, so a reader pinned to a frozen view loses its pages. */
        if (!CN_MODEL_BROKEN && state->frozen[i].refs && state->frozen[i].epoch < state->page[page_id].epoch)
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
    if (act >= ACT_STATUS_REMOVE) {
        uint8_t writer = (uint8_t)(act - ACT_STATUS_REMOVE);
        uint16_t meta = state->page[state->current_roots[ROOT_META]].content;
        return writer > 0 && ((meta >> writer) & 1u) && !writer_has_delta_entry(state, writer);
    }
    if (act >= ACT_TRIM) return state->drain_row_horizon[act - ACT_TRIM] != 0;
    if (act == ACT_DRAIN_SPLICE) return state->drain_tree != NO_DRAIN;
    if (act >= ACT_DRAIN_FREEZE) return state->drain_tree == NO_DRAIN && state->drain_steps < DRAIN_STEP_MAX;
    if (act >= ACT_READER)
        return reader_step_enabled(state, (act - ACT_READER) / READER_STEP_COUNT,
                                   (act - ACT_READER) % READER_STEP_COUNT);
    switch (act) {
    case ACT_W2_INSTALL: return state->writer_state[2] == WRITER_IDLE;
    case ACT_W2_COMMIT: return state->writer_state[2] == WRITER_ACTIVE;
    case ACT_W3_INSTALL: return state->writer_state[3] == WRITER_IDLE && state->writer_state[2] == WRITER_COMMITTED;
    case ACT_W3_COMMIT:
    case ACT_W3_ABORT: return state->writer_state[3] == WRITER_ACTIVE;
    default: return state->old_txn_active;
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
    if (added & (1u << LARGE_ENTRY)) {
        uint8_t lob = page_alloc(state, LARGE_VALUE_WRITER);
        if (lob == NO_PAGE) return "model sizing: page pool exhausted";
        added = (uint16_t)(added | lob << DELTA_LOB_SHIFT);
    }
    state->page[delta_page].content |= added;
    state->writer_state[writer] = WRITER_ACTIVE;
    return NULL;
}

/* The KS_STATUS insert and the publication happen together; the writer leaves the transaction table at once. */
static const char *commit(model_state *state, uint8_t writer)
{
    uint8_t meta_page = root_for_write(state, ROOT_META);
    if (meta_page == NO_PAGE) return "model sizing: page pool exhausted";
    state->page[meta_page].content |= (uint16_t)(1u << writer);
    state->writer_state[writer] = WRITER_COMMITTED;
    state->published_csn = writer;
    return NULL;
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
        /* An ended reader's read stays in flight until the worker collects it. */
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

static void rename_page(page_renaming *renaming, uint8_t page_id, uint8_t kind)
{
    if (page_id == NO_PAGE || renaming->new_id[page_id] != NO_PAGE) return;
    renaming->new_id[page_id] = renaming->count++;
    renaming->kind[page_id] = kind;
}

/* Each root, then the large value its page names. */
static void rename_roots(page_renaming *renaming, const model_state *state, const uint8_t *roots)
{
    static const uint8_t root_kind[ROOT_COUNT] = {KIND_PLAIN, KIND_DELTA, KIND_BASE_PLAIN, KIND_PLAIN};
    for (int i = 0; i < ROOT_COUNT; i++) {
        uint16_t content = state->page[roots[i]].content;
        rename_page(renaming, roots[i], root_kind[i]);
        if (i == ROOT_DELTA && ((content >> LARGE_ENTRY) & 1u))
            rename_page(renaming, (uint8_t)((content >> DELTA_LOB_SHIFT) & PAGE_ID_MASK), KIND_PLAIN);
        if (i == ROOT_BASE_PLAIN && (content & BASE_C_BIT))
            rename_page(renaming, (uint8_t)((content >> BASE_LOB_SHIFT) & PAGE_ID_MASK), KIND_PLAIN);
    }
}

static void apply_renaming(const page_renaming *renaming, uint8_t *page_id)
{
    if (*page_id != NO_PAGE) *page_id = renaming->new_id[*page_id];
}

/* Page ids carry no meaning, so states that differ only by them are one state: number pages in the order the
   current view, frozen views and reads in flight reach them. A freed page nothing reaches is
   dropped as if released: no one can read it again, so only the release of a reachable page can go wrong. A live
   page's write epoch matters only as "written in this epoch", the test for an in-place change. */
static void canonicalize_pages(model_state *state)
{
    page_renaming renaming = {0};
    memset(renaming.new_id, NO_PAGE, sizeof renaming.new_id);
    rename_roots(&renaming, state, state->current_roots);
    for (int i = 0; i < FROZEN_MAX; i++)
        if (state->frozen[i].refs) rename_roots(&renaming, state, state->frozen[i].roots);
    for (int i = 0; i < READER_COUNT; i++) rename_page(&renaming, state->reader[i].inflight_page, KIND_PLAIN);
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
            content = (uint16_t)((content & (BASE_A_MASK | BASE_C_BIT | BASE_D_BIT)) |
                                 renaming.new_id[(content >> BASE_LOB_SHIFT) & PAGE_ID_MASK] << BASE_LOB_SHIFT);
        page.content = content;
        if (page.status == PAGE_LIVE && page.epoch != state->epoch) page.epoch = 0;
        renamed[renaming.new_id[i]] = page;
    }
    memcpy(state->page, renamed, sizeof renamed);
    for (int i = 0; i < ROOT_COUNT; i++) {
        apply_renaming(&renaming, &state->current_roots[i]);
        for (int j = 0; j < FROZEN_MAX; j++)
            if (state->frozen[j].refs) apply_renaming(&renaming, &state->frozen[j].roots[i]);
    }
    for (int i = 0; i < READER_COUNT; i++) apply_renaming(&renaming, &state->reader[i].inflight_page);
}

static const char *apply_action(const model_state *state, int act, model_state *next)
{
    *next = *state;
    if (act >= ACT_RELEASE) {
        next->page[act - ACT_RELEASE] = (page_slot){0};
        return NULL;
    }
    if (act >= ACT_STATUS_REMOVE) {
        uint8_t meta_page = root_for_write(next, ROOT_META);
        if (meta_page == NO_PAGE) return "model sizing: page pool exhausted";
        next->page[meta_page].content &= (uint16_t)~(1u << (act - ACT_STATUS_REMOVE));
        return NULL;
    }
    if (act >= ACT_TRIM) return trim(next, act - ACT_TRIM);
    if (act == ACT_DRAIN_SPLICE) {
        const char *msg = next->drain_tree == TREE_PLAIN ? drain_splice_plain(next) : drain_splice_sum(next);
        next->drain_row_horizon[next->drain_tree] = next->drain_horizon;
        next->drain_tree = NO_DRAIN;
        next->drain_horizon = 0;
        return msg;
    }
    if (act >= ACT_DRAIN_FREEZE) {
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
    case ACT_W3_COMMIT: return commit(next, 3);
    case ACT_W3_ABORT: next->writer_state[3] = WRITER_ABORTED; return NULL;
    default: next->old_txn_active = 0; return NULL;
    }
}

static const char *model_apply(const model_state *state, uint32_t act_id, model_state *next)
{
    const char *msg = apply_action(state, (int)act_id, next);
    canonicalize_pages(next);
    return msg;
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
    if (state->old_txn_active) {
        const char *msg = check_snapshot(state, state->current_roots, OLD_TXN_SNAPSHOT,
                                         "the old read-write transaction reads a wrong value");
        if (msg) return msg;
    }
    return NULL;
}

static void model_print(const model_state *before, uint32_t act_id)
{
    static const char *const fixed_name[] = {
        "W2 installs A=2, C=large value, D tombstone, B+=2",
        "W2 commits at csn 2",
        "W3 begins at S=2 and installs A=3, B+=4",
        "W3 commits at csn 3",
        "W3 aborts",
        "the old read-write transaction (S=1) ends",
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
    else if (act == ACT_DRAIN_SPLICE)
        printf("drain splices the %s base tree at horizon %u", tree_name[before->drain_tree], before->drain_horizon);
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
    /* Before the run: W1 committed at csn 1 in an earlier epoch, the base trees are empty. */
    model_state init;
    memset(&init, 0, sizeof init);
    init.page[ROOT_META] = (page_slot){PAGE_LIVE, 0, 1u << 1};
    init.page[ROOT_DELTA] = (page_slot){PAGE_LIVE, 0, 0x7};
    init.page[ROOT_BASE_PLAIN] = (page_slot){PAGE_LIVE, 0, 0};
    init.page[ROOT_BASE_SUM] = (page_slot){PAGE_LIVE, 0, 0};
    for (int i = 0; i < ROOT_COUNT; i++) init.current_roots[i] = (uint8_t)i;
    init.writer_state[1] = WRITER_COMMITTED;
    init.reader[0] = (reader_slot){READER_ACTIVE, 1, VIEW_CURRENT, NO_PAGE};
    init.reader[1] = (reader_slot){READER_IDLE, 0, VIEW_CURRENT, NO_PAGE};
    init.epoch = 2;
    init.published_csn = 1;
    init.old_txn_active = 1;
    init.drain_tree = NO_DRAIN;
    uint32_t explored = 0;
    int result = search_run(&init, &explored);
    if (result == 0) printf("delta_merge: %u states explored, no violation\n", explored);
    return result;
}
