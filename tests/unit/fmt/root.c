/* Root record: encode and decode, every slot rule, both slots, version refusal. */
#include "cn_test.h"
#include "fmt.h"

enum : uint32_t { LOG_BLOCKS = 2048, LOG_START = FMT_LOG_RUN_OFFSET / FMT_PAGE_SIZE, FILE_PAGES = 4096 };

static void root_sample(struct fmt_root *root)
{
    *root = (struct fmt_root){
        .prologue = {.magic = FMT_ROOT_MAGIC,
                     .format_minor = 7,
                     .db_id = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16},
                     .page_size = FMT_PAGE_SIZE,
                     .feature_ro_compat = 0x10,
                     .feature_compat = 0x20},
        .generation = 5,
        .epoch = 9,
        .ckpt_csn = (uint64_t)1 << 33,
        .file_pages = FILE_PAGES,
        .catalog_version = 3,
        .log_epoch = 10,
        .log_start_page = LOG_START,
        .log_blocks = LOG_BLOCKS,
        .meta = {{FILE_PAGES - 1, 9}, 2, FMT_PAGE_LEAF_SLOTTED, 0, 0, 0, {0}, 12, 400},
        .delta = {{0, 0}, 0, 0, 0, 0, 0, {0}, 0, 0},
        .sm_root = {LOG_START + LOG_BLOCKS, 8},
        .sm_height = 1,
        .sm_free_pages = 1700,
        .freed_runs = 2,
        .txn_id_bound = (uint64_t)1 << 40,
        .outcome_floor_txn = 77,
        .n_pins = 1,
        .maint_reserve_pages = 64,
        .created_wall_ns = 1,
        .written_wall_ns = UINT64_MAX,
        .writer_version = "constellation 0.1",
        .floor_hold_csn = ((uint64_t)1 << 33) + ((uint64_t)1 << 20),
    };
    root->pins[0] = (struct fmt_durable_pin){
        4, 8, 15, {{2500, 7}, 1, FMT_PAGE_LEAF_PACKED, 4, 0, 4, {0}, 1, 2}, {{0, 0}, 0, 0, 0, 0, 0, {0}, 0, 0}};
}

/* Recomputes both checksums after bytes were changed in place. */
static void reseal(uint8_t *rec)
{
    uint32_t prologue_crc = base_crc32c(0, rec, 60);
    base_wcursor cur = {rec + 60, rec + 64};
    CN_ASSERT(base_wr_u32le(&cur, prologue_crc));
    cur = (base_wcursor){rec + FMT_ROOT_BODY_CRC_OFFSET, rec + FMT_ROOT_BYTES};
    uint32_t body_crc =
        base_crc32c(prologue_crc, rec + FMT_PROLOGUE_BYTES, FMT_ROOT_BODY_CRC_OFFSET - FMT_PROLOGUE_BYTES);
    CN_ASSERT(base_wr_u32le(&cur, body_crc));
}

static cn_status decode(const uint8_t *rec, size_t len, struct fmt_root *out, struct base_error *err)
{
    base_cursor input = {rec, rec + len};
    return fmt_root_decode(input, (uint64_t)FILE_PAGES * FMT_PAGE_SIZE, out, err);
}

CN_TEST(u_fmt_root_decode)
{
    static struct fmt_root root;
    static struct fmt_root back;
    static uint8_t rec[FMT_ROOT_BYTES];
    static uint8_t again[FMT_ROOT_BYTES];
    struct base_error err;
    root_sample(&root);
    fmt_root_encode(&root, rec);
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_OK);
    fmt_root_encode(&back, again);
    CN_CHECK(memcmp(rec, again, FMT_ROOT_BYTES) == 0);
    CN_CHECK(back.generation == 5 && back.ckpt_csn == root.ckpt_csn && back.written_wall_ns == UINT64_MAX);
    CN_CHECK(back.pins[0].meta.root.page_id == 2500 && back.n_pins == 1 && back.meta.n_entries == 400);
    CN_CHECK(strcmp(back.writer_version, "constellation 0.1") == 0 && back.prologue.db_id[15] == 16);
    CN_CHECK(back.prologue.feature_ro_compat == 0x10 && back.prologue.format_minor == 7);

    struct fmt_prologue prologue;
    CN_CHECK(fmt_prologue_check((base_cursor){rec, rec + FMT_PROLOGUE_BYTES}, &prologue) == CN_OK);
    CN_CHECK(prologue.page_size == FMT_PAGE_SIZE && prologue.magic == FMT_ROOT_MAGIC);
    CN_CHECK(fmt_prologue_check((base_cursor){rec, rec + FMT_PROLOGUE_BYTES - 1}, &prologue) == CN_ERR_CORRUPT_ROOT);
    CN_CHECK(decode(rec, FMT_ROOT_BYTES - 1, &back, &err) == CN_ERR_CORRUPT_ROOT && back.generation == 0 &&
             strcmp(err.message, "root: slot shorter than the root record") == 0);
    CN_CHECK(decode(rec, sizeof rec, &back, nullptr) == CN_OK);
    CN_CHECK(fmt_root_decode((base_cursor){rec, rec + sizeof rec}, (uint64_t)FILE_PAGES * FMT_PAGE_SIZE - 1, &back,
                             &err) == CN_ERR_CORRUPT_ROOT &&
             strcmp(err.message, "root: file_pages beyond the file size") == 0);
}

#define ROOT_RESERVED  "root: reserved byte not zero or tree reference invalid"
#define ROOT_REFERENCE "root: page reference in the slot or log area or beyond file_pages"
#define ROOT_VERSION   "root: unknown format_major or feature_incompat bit"
#define ROOT_PROLOGUE  "root: prologue magic, checksum or reserved bytes"

/* One broken rule per case, applied to the struct before encoding. */
static void break_flags(struct fmt_root *root)
{
    root->flags = 1;
}
static void break_log_start(struct fmt_root *root)
{
    root->log_start_page = LOG_START + 1;
}
static void break_log_small(struct fmt_root *root)
{
    root->log_blocks = FMT_LOG_BYTES_MIN / FMT_PAGE_SIZE - 1;
}
static void break_log_large(struct fmt_root *root)
{
    root->log_blocks = FMT_LOG_BYTES_MAX / FMT_PAGE_SIZE + 1;
}
static void break_log_run(struct fmt_root *root)
{
    root->file_pages = LOG_START + LOG_BLOCKS - 1;
    root->meta.root.page_id = 0;
    root->sm_root.page_id = 0;
    root->pins[0].meta.root.page_id = 0;
}
static void break_sm_low(struct fmt_root *root)
{
    root->sm_height = 0;
}
static void break_sm_high(struct fmt_root *root)
{
    root->sm_height = FMT_SM_HEIGHT_MAX + 1;
}
static void break_pins(struct fmt_root *root)
{
    root->n_pins = FMT_DURABLE_PINS + 1;
}
static void break_meta(struct fmt_root *root)
{
    root->meta.root.page_id = FILE_PAGES;
}
static void break_sm_root(struct fmt_root *root)
{
    root->sm_root.page_id = FILE_PAGES;
}
static void break_pin(struct fmt_root *root)
{
    root->pins[0].delta.root.page_id = FILE_PAGES;
}
static void break_meta_in_slots(struct fmt_root *root)
{
    root->meta.root.page_id = 5;
}
static void break_sm_root_in_log(struct fmt_root *root)
{
    root->sm_root.page_id = LOG_START;
}
static void break_pin_in_log(struct fmt_root *root)
{
    root->pins[0].meta.root.page_id = LOG_START + LOG_BLOCKS - 1;
}
static void break_major(struct fmt_root *root)
{
    root->prologue.format_major = 1;
}
static void break_incompat(struct fmt_root *root)
{
    root->prologue.feature_incompat = 1u << 31;
}
static void break_page_size(struct fmt_root *root)
{
    root->prologue.page_size = 2 * FMT_PAGE_SIZE;
}
static void break_magic(struct fmt_root *root)
{
    root->prologue.magic ^= 1;
}

CN_TEST(u_fmt_root_rules)
{
    static const struct {
        void (*apply)(struct fmt_root *root);
        cn_status code;
        const char *message;
    } cases[] = {
        {break_flags, CN_ERR_CORRUPT_ROOT, ROOT_RESERVED},
        {break_log_start, CN_ERR_CORRUPT_ROOT, "root: log_start_page"},
        {break_log_small, CN_ERR_CORRUPT_ROOT, "root: log_blocks outside the log size limits"},
        {break_log_large, CN_ERR_CORRUPT_ROOT, "root: log_blocks outside the log size limits"},
        {break_log_run, CN_ERR_CORRUPT_ROOT, "root: log run beyond file_pages"},
        {break_sm_low, CN_ERR_CORRUPT_ROOT, "root: sm_height"},
        {break_sm_high, CN_ERR_CORRUPT_ROOT, "root: sm_height"},
        {break_pins, CN_ERR_CORRUPT_ROOT, "root: n_pins"},
        {break_meta, CN_ERR_CORRUPT_ROOT, ROOT_REFERENCE},
        {break_sm_root, CN_ERR_CORRUPT_ROOT, ROOT_REFERENCE},
        {break_pin, CN_ERR_CORRUPT_ROOT, ROOT_REFERENCE},
        {break_meta_in_slots, CN_ERR_CORRUPT_ROOT, ROOT_REFERENCE},
        {break_sm_root_in_log, CN_ERR_CORRUPT_ROOT, ROOT_REFERENCE},
        {break_pin_in_log, CN_ERR_CORRUPT_ROOT, ROOT_REFERENCE},
        {break_major, CN_ERR_FORMAT_VERSION, ROOT_VERSION},
        {break_incompat, CN_ERR_FORMAT_VERSION, ROOT_VERSION},
        {break_page_size, CN_ERR_FORMAT_FEATURE, "root: unsupported page_size"},
        {break_magic, CN_ERR_CORRUPT_ROOT, ROOT_PROLOGUE},
    };
    static struct fmt_root root;
    static struct fmt_root back;
    static uint8_t rec[FMT_ROOT_BYTES];
    struct base_error err;
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        root_sample(&root);
        cases[i].apply(&root);
        fmt_root_encode(&root, rec);
        if (decode(rec, sizeof rec, &back, &err) != cases[i].code) printf("  case %u\n", i);
        CN_CHECK(err.code == cases[i].code && strcmp(err.message, cases[i].message) == 0 && back.generation == 0);
    }

    // A pin past n_pins is not checked.
    root_sample(&root);
    root.pins[1].meta.root.page_id = FILE_PAGES;
    fmt_root_encode(&root, rec);
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_OK);

    // Reserved bytes, an invalid tree reference and torn bytes, with checksums recomputed or not.
    // Pads too: sm_height's (225, 231), n_pins' (300, 303), and those of the meta, delta and last pin's tree
    // references.
    static const uint32_t reserved_offsets[] = {48,  59,  124, 225, 231, 240, 271, 296,  300,
                                                303, 304, 368, 623, 149, 191, 983, 1048, 4091};
    for (uint32_t i = 0; i < sizeof reserved_offsets / sizeof reserved_offsets[0]; i++) {
        root_sample(&root);
        fmt_root_encode(&root, rec);
        rec[reserved_offsets[i]] = 1;
        reseal(rec);
        cn_status status = decode(rec, sizeof rec, &back, &err);
        if (status != CN_ERR_CORRUPT_ROOT) printf("  offset %u\n", reserved_offsets[i]);
        const char *rule = reserved_offsets[i] < FMT_PROLOGUE_BYTES ? ROOT_PROLOGUE : ROOT_RESERVED;
        CN_CHECK(status == CN_ERR_CORRUPT_ROOT && strcmp(err.message, rule) == 0);
    }
    root_sample(&root);
    fmt_root_encode(&root, rec);
    rec[128 + 18] = FMT_ARITY_MAX + 1;
    reseal(rec);
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_ERR_CORRUPT_ROOT && strcmp(err.message, ROOT_RESERVED) == 0);
    fmt_root_encode(&root, rec);
    rec[2000] ^= 0x40;
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_ERR_CORRUPT_ROOT &&
             strcmp(err.message, "root: body checksum") == 0);
    fmt_root_encode(&root, rec);
    rec[30] ^= 0x40;
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_ERR_CORRUPT_ROOT && strcmp(err.message, ROOT_PROLOGUE) == 0);
}

/* Both slots of a file head, as read with one transfer of the sector size. */
static uint8_t file_head[FMT_SLOT_B_OFFSET + FMT_SLOT_SPAN];

CN_TEST(u_fmt_root_bootstrap)
{
    static struct fmt_root root;
    static struct fmt_root slot_a;
    static struct fmt_root slot_b;
    struct base_error err;
    static const uint32_t sectors[] = {4096, 16384};
    for (uint32_t i = 0; i < sizeof sectors / sizeof sectors[0]; i++) {
        memset(file_head, 0, sizeof file_head);
        root_sample(&root);
        root.generation = 4;
        fmt_root_encode(&root, file_head + FMT_SLOT_B_OFFSET);
        root.generation = 5;
        fmt_root_encode(&root, file_head + FMT_SLOT_A_OFFSET);
        // Slot A torn: its second half never reached the disk.
        memset(file_head + FMT_ROOT_BYTES / 2, 0, FMT_ROOT_BYTES / 2);
        CN_CHECK(decode(file_head + FMT_SLOT_A_OFFSET, sectors[i], &slot_a, &err) == CN_ERR_CORRUPT_ROOT);
        CN_CHECK(decode(file_head + FMT_SLOT_B_OFFSET, sectors[i], &slot_b, &err) == CN_OK);
        CN_CHECK(slot_b.generation == 4);
    }

    // Two valid slots of one file agree on db_id; a slot of another database beside them is refused.
    root_sample(&root);
    fmt_root_encode(&root, file_head + FMT_SLOT_A_OFFSET);
    root.prologue.db_id[0] ^= 1;
    fmt_root_encode(&root, file_head + FMT_SLOT_B_OFFSET);
    CN_CHECK(decode(file_head + FMT_SLOT_A_OFFSET, FMT_ROOT_BYTES, &slot_a, &err) == CN_OK);
    CN_CHECK(decode(file_head + FMT_SLOT_B_OFFSET, FMT_ROOT_BYTES, &slot_b, &err) == CN_OK);
    CN_CHECK(fmt_prologues_agree(&slot_a.prologue, &slot_a.prologue));
    CN_CHECK(!fmt_prologues_agree(&slot_a.prologue, &slot_b.prologue));
    // page_size and format_major too: this build reads one of each, so such a pair is compared as decoded structs.
    struct fmt_prologue other = slot_a.prologue;
    other.page_size = 16384;
    CN_CHECK(!fmt_prologues_agree(&slot_a.prologue, &other));
    other = slot_a.prologue;
    other.format_major = 1;
    CN_CHECK(!fmt_prologues_agree(&other, &slot_a.prologue));

    // A prologue with another page size is refused on its own.
    root_sample(&root);
    root.prologue.page_size = 16384;
    fmt_root_encode(&root, file_head);
    struct fmt_prologue prologue;
    CN_CHECK(fmt_prologue_check((base_cursor){file_head, file_head + FMT_ROOT_BYTES}, &prologue) ==
             CN_ERR_FORMAT_FEATURE);
}

CN_TEST(u_fmt_version_refuse)
{
    static struct fmt_root root;
    static struct fmt_root back;
    struct base_error err;
    memset(file_head, 0, sizeof file_head);
    root_sample(&root);
    fmt_root_encode(&root, file_head + FMT_SLOT_B_OFFSET);
    // A newer format may lay out its body differently: its prologue alone refuses it, before any body rule.
    static const struct {
        uint32_t major_step;
        uint32_t incompat;
    } newer[] = {{1, 0}, {0, 1u << 31}};
    for (uint32_t i = 0; i < sizeof newer / sizeof newer[0]; i++) {
        root_sample(&root);
        root.prologue.format_major += newer[i].major_step;
        root.prologue.feature_incompat = newer[i].incompat;
        root.generation += 1;
        fmt_root_encode(&root, file_head + FMT_SLOT_A_OFFSET);
        memset(file_head + FMT_SLOT_A_OFFSET + FMT_PROLOGUE_BYTES, 0xEE, FMT_ROOT_BYTES - FMT_PROLOGUE_BYTES);
        CN_CHECK(decode(file_head + FMT_SLOT_A_OFFSET, FMT_ROOT_BYTES, &back, &err) == CN_ERR_FORMAT_VERSION);
        CN_CHECK(err.code == CN_ERR_FORMAT_VERSION && strstr(err.message, "format_major") != nullptr);
        CN_CHECK(back.generation == 0 && back.prologue.magic == 0);
        struct fmt_prologue prologue;
        CN_CHECK(fmt_prologue_check((base_cursor){file_head, file_head + FMT_PROLOGUE_BYTES}, &prologue) ==
                 CN_ERR_FORMAT_VERSION);
    }
    CN_CHECK(decode(file_head + FMT_SLOT_B_OFFSET, FMT_ROOT_BYTES, &back, &err) == CN_OK && back.generation == 5);
}
