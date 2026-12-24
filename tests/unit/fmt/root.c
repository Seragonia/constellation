/* Root record: encode and decode, every slot rule, both slots, and version refusal. */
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
        .corruption_page = UINT64_MAX - 1,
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

/* Writes width bytes of value, little-endian, at offset, as a field of a root record. */
static void put_field(uint8_t *rec, uint32_t offset, uint32_t width, uint64_t value)
{
    for (uint32_t i = 0; i < width; i++) rec[offset + i] = (uint8_t)(value >> (8 * i));
}

/* The sample root encoded, then one field changed in place and both checksums recomputed. */
static void sample_with(uint8_t *rec, uint32_t offset, uint32_t width, uint64_t value)
{
    static struct fmt_root root;
    root_sample(&root);
    CN_ASSERT(fmt_root_encode(&root, rec));
    put_field(rec, offset, width, value);
    reseal(rec);
}

CN_TEST(u_fmt_root_decode)
{
    static struct fmt_root root;
    static struct fmt_root back;
    static uint8_t rec[FMT_ROOT_BYTES];
    static uint8_t again[FMT_ROOT_BYTES];
    struct base_error err;
    root_sample(&root);
    CN_CHECK(fmt_root_encode(&root, rec));
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_OK);
    CN_CHECK(fmt_root_encode(&back, again));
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

/* The creation record checks as one, never as a root prologue, and any changed byte voids it. */
CN_TEST(u_fmt_creation_record)
{
    static const uint8_t id[16] = {1, 2, 3};
    uint8_t rec[FMT_PROLOGUE_BYTES];
    fmt_creation_encode(id, rec);
    struct fmt_prologue prologue;
    CN_CHECK(fmt_creation_check((base_cursor){rec, rec + sizeof rec}));
    CN_CHECK(fmt_prologue_check((base_cursor){rec, rec + sizeof rec}, &prologue) == CN_ERR_CORRUPT_ROOT);
    CN_CHECK(!fmt_creation_check((base_cursor){rec, rec + sizeof rec - 1}));
    for (uint32_t i = 0; i < sizeof rec; i++) {
        rec[i] ^= 0x10;
        CN_CHECK(!fmt_creation_check((base_cursor){rec, rec + sizeof rec}));
        rec[i] ^= 0x10;
    }
    static struct fmt_root root;
    static uint8_t full[FMT_ROOT_BYTES];
    root_sample(&root);
    CN_CHECK(fmt_root_encode(&root, full) && !fmt_creation_check((base_cursor){full, full + sizeof full}));
}

#define ROOT_RESERVED  "root: reserved byte not zero or tree reference invalid"
#define ROOT_REFERENCE "root: page reference in the slot or log area or beyond file_pages"
#define ROOT_VERSION   "root: unknown format_major or feature_incompat bit"
#define ROOT_PROLOGUE  "root: prologue magic, checksum or reserved bytes"
#define ROOT_PIN       "root: pin past n_pins not zero"
#define ROOT_WRITER    "root: writer_version not printable ASCII then zero padded"

/* Byte offsets of the fields that the cases break. The pins start at 624 and take 104 bytes each. */
enum : uint32_t {
    AT_EPOCH = 72,
    AT_CKPT_CSN = 80,
    AT_FILE_PAGES = 88,
    AT_LOG_START = 112,
    AT_LOG_BLOCKS = 120,
    AT_FLAGS = 124,
    AT_META_PAGE = 128,
    AT_SM_ROOT_PAGE = 208,
    AT_SM_HEIGHT = 224,
    AT_TXN_BOUND = 280,
    AT_N_PINS = 298,
    AT_WRITER = 336,
    AT_PIN0 = 624,
    AT_PIN0_META_PAGE = 648,
    AT_PIN1 = 728,
};

/* One broken rule per case: the change to the struct, which the encoder refuses, and the same change to the bytes of
 * the encoded sample, which the decoder refuses. */
static void break_flags(struct fmt_root *root)
{
    root->flags = 1;
}
static void break_file_pages(struct fmt_root *root)
{
    root->file_pages = FMT_SM_PAGES_MAX + 1;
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
    root->pins[0].meta.root.page_id = FILE_PAGES;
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
static void break_unused_pin(struct fmt_root *root)
{
    root->pins[1].job = 1;
}
static void break_writer_high(struct fmt_root *root)
{
    root->writer_version[0] = (char)0x80;
}
static void break_writer_control(struct fmt_root *root)
{
    root->writer_version[0] = 0x1F;
}
static void break_writer_tail(struct fmt_root *root)
{
    root->writer_version[31] = 'x';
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
        const char *message;
        uint64_t value;
        uint32_t offset;
        uint32_t width;
        cn_status code;
    } cases[] = {
        {break_flags, ROOT_RESERVED, 1, AT_FLAGS, 4, CN_ERR_CORRUPT_ROOT},
        {break_file_pages, "root: file_pages beyond the largest file", FMT_SM_PAGES_MAX + 1, AT_FILE_PAGES, 8,
         CN_ERR_CORRUPT_ROOT},
        {break_log_start, "root: log_start_page", LOG_START + 1, AT_LOG_START, 8, CN_ERR_CORRUPT_ROOT},
        {break_log_small, "root: log_blocks outside the log size limits", FMT_LOG_BYTES_MIN / FMT_PAGE_SIZE - 1,
         AT_LOG_BLOCKS, 4, CN_ERR_CORRUPT_ROOT},
        {break_log_large, "root: log_blocks outside the log size limits", FMT_LOG_BYTES_MAX / FMT_PAGE_SIZE + 1,
         AT_LOG_BLOCKS, 4, CN_ERR_CORRUPT_ROOT},
        {break_log_run, "root: log run beyond file_pages", LOG_START + LOG_BLOCKS - 1, AT_FILE_PAGES, 8,
         CN_ERR_CORRUPT_ROOT},
        {break_sm_low, "root: sm_height", 0, AT_SM_HEIGHT, 1, CN_ERR_CORRUPT_ROOT},
        {break_sm_high, "root: sm_height", FMT_SM_HEIGHT_MAX + 1, AT_SM_HEIGHT, 1, CN_ERR_CORRUPT_ROOT},
        {break_pins, "root: n_pins", FMT_DURABLE_PINS + 1, AT_N_PINS, 2, CN_ERR_CORRUPT_ROOT},
        {break_meta, ROOT_REFERENCE, FILE_PAGES, AT_META_PAGE, 8, CN_ERR_CORRUPT_ROOT},
        {break_sm_root, ROOT_REFERENCE, FILE_PAGES, AT_SM_ROOT_PAGE, 8, CN_ERR_CORRUPT_ROOT},
        {break_pin, ROOT_REFERENCE, FILE_PAGES, AT_PIN0_META_PAGE, 8, CN_ERR_CORRUPT_ROOT},
        {break_meta_in_slots, ROOT_REFERENCE, 5, AT_META_PAGE, 8, CN_ERR_CORRUPT_ROOT},
        {break_sm_root_in_log, ROOT_REFERENCE, LOG_START, AT_SM_ROOT_PAGE, 8, CN_ERR_CORRUPT_ROOT},
        {break_pin_in_log, ROOT_REFERENCE, LOG_START + LOG_BLOCKS - 1, AT_PIN0_META_PAGE, 8, CN_ERR_CORRUPT_ROOT},
        {break_unused_pin, ROOT_PIN, 1, AT_PIN1, 8, CN_ERR_CORRUPT_ROOT},
        {break_writer_high, ROOT_WRITER, 0x80, AT_WRITER, 1, CN_ERR_CORRUPT_ROOT},
        {break_writer_control, ROOT_WRITER, 0x1F, AT_WRITER, 1, CN_ERR_CORRUPT_ROOT},
        {break_writer_tail, ROOT_WRITER, 'x', AT_WRITER + 31, 1, CN_ERR_CORRUPT_ROOT},
        {break_major, ROOT_VERSION, 1, 8, 4, CN_ERR_FORMAT_VERSION},
        {break_incompat, ROOT_VERSION, 1u << 31, 36, 4, CN_ERR_FORMAT_VERSION},
        {break_page_size, "root: unsupported page_size", 2 * (uint64_t)FMT_PAGE_SIZE, 32, 4, CN_ERR_FORMAT_FEATURE},
        {break_magic, ROOT_PROLOGUE, FMT_ROOT_MAGIC ^ 1, 0, 8, CN_ERR_CORRUPT_ROOT},
    };
    static struct fmt_root root;
    static struct fmt_root back;
    static uint8_t rec[FMT_ROOT_BYTES];
    struct base_error err;
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        root_sample(&root);
        cases[i].apply(&root);
        CN_CHECK(!fmt_root_encode(&root, rec));
        sample_with(rec, cases[i].offset, cases[i].width, cases[i].value);
        cn_status status = decode(rec, sizeof rec, &back, &err);
        if (status != cases[i].code || strcmp(err.message, cases[i].message) != 0)
            printf("  case %u: %s\n", i, err.message);
        CN_CHECK(status == cases[i].code && strcmp(err.message, cases[i].message) == 0 && back.generation == 0);
    }
    // A whole valid pin past n_pins is refused too.
    root_sample(&root);
    root.pins[1] = root.pins[0];
    CN_CHECK(!fmt_root_encode(&root, rec));
    sample_with(rec, 0, 0, 0);
    memcpy(rec + AT_PIN1, rec + AT_PIN0, AT_PIN1 - AT_PIN0);
    reseal(rec);
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_ERR_CORRUPT_ROOT && strcmp(err.message, ROOT_PIN) == 0);

    // The largest file and a full 32-byte writer_version are accepted.
    sample_with(rec, AT_FILE_PAGES, 8, FMT_SM_PAGES_MAX);
    CN_CHECK(fmt_root_decode((base_cursor){rec, rec + sizeof rec}, UINT64_MAX, &back, &err) == CN_OK);
    root_sample(&root);
    memset(root.writer_version, '~', sizeof root.writer_version);
    CN_CHECK(fmt_root_encode(&root, rec) && decode(rec, sizeof rec, &back, &err) == CN_OK);

    // Reserved bytes, an invalid tree reference and torn bytes, with or without recomputed checksums. The pads are
    // covered too: those of sm_height (225, 231), of n_pins (300, 303), and of the tree references of the meta, the
    // delta and the last pin.
    static const uint32_t reserved_offsets[] = {48,  59,  124, 225, 231, 240, 271, 296,  300,
                                                303, 304, 368, 623, 149, 191, 983, 1056, 4091};
    for (uint32_t i = 0; i < sizeof reserved_offsets / sizeof reserved_offsets[0]; i++) {
        sample_with(rec, reserved_offsets[i], 1, 1);
        cn_status status = decode(rec, sizeof rec, &back, &err);
        if (status != CN_ERR_CORRUPT_ROOT) printf("  offset %u\n", reserved_offsets[i]);
        const char *rule = reserved_offsets[i] < FMT_PROLOGUE_BYTES ? ROOT_PROLOGUE : ROOT_RESERVED;
        CN_CHECK(status == CN_ERR_CORRUPT_ROOT && strcmp(err.message, rule) == 0);
    }
    sample_with(rec, AT_META_PAGE + 18, 1, FMT_ARITY_MAX + 1);
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_ERR_CORRUPT_ROOT && strcmp(err.message, ROOT_RESERVED) == 0);
    sample_with(rec, 2000, 1, 0x40);
    rec[2000] = 0;
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_ERR_CORRUPT_ROOT &&
             strcmp(err.message, "root: body checksum") == 0);
    sample_with(rec, 30, 1, 0x40);
    rec[30] = 0x41;
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_ERR_CORRUPT_ROOT && strcmp(err.message, ROOT_PROLOGUE) == 0);

    // A slot is read as a single transfer of the sector size, with zero bytes after the root record.
    static uint8_t slot[2 * FMT_ROOT_BYTES];
    root_sample(&root);
    CN_CHECK(fmt_root_encode(&root, slot));
    CN_CHECK(decode(slot, sizeof slot, &back, &err) == CN_OK);
    slot[sizeof slot - 1] = 1;
    CN_CHECK(decode(slot, sizeof slot, &back, &err) == CN_ERR_CORRUPT_ROOT &&
             strcmp(err.message, "root: slot byte after the root record not zero") == 0);
    slot[sizeof slot - 1] = 0;
    slot[FMT_ROOT_BYTES] = 1;
    CN_CHECK(decode(slot, sizeof slot, &back, &err) == CN_ERR_CORRUPT_ROOT);
}

CN_TEST(u_fmt_root_bounds)
{
    static const struct {
        uint32_t offset;
        uint64_t largest;
        const char *message;
    } fields[] = {
        {64, FMT_EPOCH_MAX, "root: generation beyond the largest generation"},
        {AT_EPOCH, FMT_EPOCH_MAX, "root: epoch beyond the largest epoch"},
        {96, FMT_EPOCH_MAX, "root: catalog_version beyond the largest version"},
        {104, FMT_EPOCH_MAX, "root: log_epoch beyond the largest epoch"},
        {AT_CKPT_CSN, FMT_ID_SPACE_MAX, "root: ckpt_csn beyond the id space"},
        {AT_TXN_BOUND, FMT_ID_SPACE_MAX, "root: txn_id_bound beyond the id space"},
    };
    static struct fmt_root back;
    static uint8_t rec[FMT_ROOT_BYTES];
    struct base_error err;
    for (uint32_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        sample_with(rec, fields[i].offset, 8, fields[i].largest);
        CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_OK);
        sample_with(rec, fields[i].offset, 8, fields[i].largest + 1);
        CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_ERR_CORRUPT_ROOT && back.generation == 0 &&
                 strcmp(err.message, fields[i].message) == 0);
    }
    sample_with(rec, AT_TXN_BOUND, 8, UINT64_MAX);
    CN_CHECK(decode(rec, sizeof rec, &back, &err) == CN_ERR_CORRUPT_ROOT);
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
        CN_CHECK(fmt_root_encode(&root, file_head + FMT_SLOT_B_OFFSET));
        root.generation = 5;
        CN_CHECK(fmt_root_encode(&root, file_head + FMT_SLOT_A_OFFSET));
        // Slot A is torn: its second half never reached the disk.
        memset(file_head + FMT_ROOT_BYTES / 2, 0, FMT_ROOT_BYTES / 2);
        CN_CHECK(decode(file_head + FMT_SLOT_A_OFFSET, sectors[i], &slot_a, &err) == CN_ERR_CORRUPT_ROOT);
        CN_CHECK(decode(file_head + FMT_SLOT_B_OFFSET, sectors[i], &slot_b, &err) == CN_OK);
        CN_CHECK(slot_b.generation == 4);
    }

    // Two valid slots of one file agree on db_id. A slot of another database beside them is refused.
    root_sample(&root);
    CN_CHECK(fmt_root_encode(&root, file_head + FMT_SLOT_A_OFFSET));
    root.prologue.db_id[0] ^= 1;
    CN_CHECK(fmt_root_encode(&root, file_head + FMT_SLOT_B_OFFSET));
    CN_CHECK(decode(file_head + FMT_SLOT_A_OFFSET, FMT_ROOT_BYTES, &slot_a, &err) == CN_OK);
    CN_CHECK(decode(file_head + FMT_SLOT_B_OFFSET, FMT_ROOT_BYTES, &slot_b, &err) == CN_OK);
    CN_CHECK(fmt_prologues_agree(&slot_a.prologue, &slot_a.prologue));
    CN_CHECK(!fmt_prologues_agree(&slot_a.prologue, &slot_b.prologue));
    // page_size and format_major must agree too. This build reads only one of each, so such a pair is compared as
    // decoded structs.
    struct fmt_prologue other = slot_a.prologue;
    other.page_size = 16384;
    CN_CHECK(!fmt_prologues_agree(&slot_a.prologue, &other));
    other = slot_a.prologue;
    other.format_major = 1;
    CN_CHECK(!fmt_prologues_agree(&other, &slot_a.prologue));

    // A prologue with another page size is refused on its own.
    sample_with(file_head, 32, 4, 16384);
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
    CN_CHECK(fmt_root_encode(&root, file_head + FMT_SLOT_B_OFFSET));
    // A newer format may lay out its body differently, so its prologue alone refuses it, before any body rule.
    static const struct {
        uint32_t offset;
        uint32_t value;
    } newer[] = {{8, 1}, {36, 1u << 31}};
    for (uint32_t i = 0; i < sizeof newer / sizeof newer[0]; i++) {
        sample_with(file_head + FMT_SLOT_A_OFFSET, newer[i].offset, 4, newer[i].value);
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
