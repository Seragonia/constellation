/* The root record: checks the prologue, decodes under every slot rule, and encodes with both checksums. */
#include "fmt_cursor.h"

/* The format that this build reads and writes, and the feature_incompat bits that it knows: none yet. */
enum : uint32_t { ROOT_FORMAT_MAJOR = 0, ROOT_INCOMPAT_KNOWN = 0, PROLOGUE_CRC_OFFSET = 60 };

/* The version and feature rules of a prologue whose magic and checksum passed. */
static cn_status prologue_status(const struct fmt_prologue *prologue)
{
    if (prologue->format_major != ROOT_FORMAT_MAJOR || (prologue->feature_incompat & ~ROOT_INCOMPAT_KNOWN) != 0)
        return CN_ERR_FORMAT_VERSION;
    return prologue->page_size == FMT_PAGE_SIZE ? CN_OK : CN_ERR_FORMAT_FEATURE;
}

/* The 64 prologue bytes under magic, which tells a root from a creation record. */
static cn_status prologue_read(base_cursor input, uint64_t magic, struct fmt_prologue *out)
{
    *out = (struct fmt_prologue){0};
    struct fmt_prologue prologue = {0};
    const uint8_t *start = input.p;
    bool ok = base_rd_u64le(&input, &prologue.magic) && base_rd_u32le(&input, &prologue.format_major) &&
              base_rd_u32le(&input, &prologue.format_minor) &&
              fmt_rd_copy(&input, prologue.db_id, sizeof prologue.db_id) &&
              base_rd_u32le(&input, &prologue.page_size) && base_rd_u32le(&input, &prologue.feature_incompat) &&
              base_rd_u32le(&input, &prologue.feature_ro_compat) && base_rd_u32le(&input, &prologue.feature_compat) &&
              fmt_rd_zeros(&input, sizeof prologue.reserved_48) && base_rd_u32le(&input, &prologue.prologue_crc);
    if (!ok || prologue.magic != magic || prologue.prologue_crc != base_crc32c(0, start, PROLOGUE_CRC_OFFSET))
        return CN_ERR_CORRUPT_ROOT;
    cn_status status = prologue_status(&prologue);
    if (status == CN_OK) *out = prologue;
    return status;
}

/* Writes bytes 0-63 of rec, the crc last. */
static void prologue_write(const struct fmt_prologue *prologue, uint8_t rec[FMT_PROLOGUE_BYTES])
{
    base_wcursor cur = {rec, rec + FMT_PROLOGUE_BYTES};
    bool ok = base_wr_u64le(&cur, prologue->magic) && base_wr_u32le(&cur, prologue->format_major) &&
              base_wr_u32le(&cur, prologue->format_minor) &&
              base_wr_bytes(&cur, prologue->db_id, sizeof prologue->db_id) &&
              base_wr_u32le(&cur, prologue->page_size) && base_wr_u32le(&cur, prologue->feature_incompat) &&
              base_wr_u32le(&cur, prologue->feature_ro_compat) && base_wr_u32le(&cur, prologue->feature_compat) &&
              fmt_wr_zeros(&cur, sizeof prologue->reserved_48) &&
              base_wr_u32le(&cur, base_crc32c(0, rec, PROLOGUE_CRC_OFFSET));
    CN_ASSERT(ok && cur.p == cur.end);
}

cn_status fmt_prologue_check(base_cursor input, struct fmt_prologue *out)
{
    return prologue_read(input, FMT_ROOT_MAGIC, out);
}

void fmt_creation_encode(const uint8_t db_id[16], uint8_t rec[FMT_PROLOGUE_BYTES])
{
    struct fmt_prologue prologue = {.magic = FMT_CREATION_MAGIC, .page_size = FMT_PAGE_SIZE};
    memcpy(prologue.db_id, db_id, sizeof prologue.db_id);
    prologue_write(&prologue, rec);
}

bool fmt_creation_check(base_cursor input)
{
    struct fmt_prologue prologue;
    return prologue_read(input, FMT_CREATION_MAGIC, &prologue) == CN_OK;
}

bool fmt_prologues_agree(const struct fmt_prologue *slot_a, const struct fmt_prologue *slot_b)
{
    return memcmp(slot_a->db_id, slot_b->db_id, sizeof slot_a->db_id) == 0 && slot_a->page_size == slot_b->page_size &&
           slot_a->format_major == slot_b->format_major;
}

static cn_status root_refuse(struct fmt_root *out, struct base_error *err, cn_status code, const char *rule)
{
    *out = (struct fmt_root){0};
    return base_error_set(err, code, 0, rule);
}

static bool pin_decode(base_cursor *cur, struct fmt_durable_pin *pin)
{
    return base_rd_u64le(cur, &pin->job) && base_rd_u64le(cur, &pin->epoch) && base_rd_u64le(cur, &pin->csn) &&
           fmt_tree_ref_decode(cur, &pin->meta) && fmt_tree_ref_decode(cur, &pin->delta);
}

static bool pin_encode(const struct fmt_durable_pin *pin, base_wcursor *cur)
{
    return base_wr_u64le(cur, pin->job) && base_wr_u64le(cur, pin->epoch) && base_wr_u64le(cur, pin->csn) &&
           fmt_tree_ref_encode(&pin->meta, cur) && fmt_tree_ref_encode(&pin->delta, cur);
}

static bool root_body_decode(base_cursor *body, struct fmt_root *root)
{
    bool ok = base_rd_u64le(body, &root->generation) && base_rd_u64le(body, &root->epoch) &&
              base_rd_u64le(body, &root->ckpt_csn) && base_rd_u64le(body, &root->file_pages) &&
              base_rd_u64le(body, &root->catalog_version) && base_rd_u64le(body, &root->log_epoch) &&
              base_rd_u64le(body, &root->log_start_page) && base_rd_u32le(body, &root->log_blocks) &&
              base_rd_u32le(body, &root->flags) && fmt_tree_ref_decode(body, &root->meta) &&
              fmt_tree_ref_decode(body, &root->delta) && fmt_pref_decode(body, &root->sm_root) &&
              base_rd_u8(body, &root->sm_height) && fmt_rd_zeros(body, sizeof root->sm_height_pad) &&
              base_rd_u64le(body, &root->sm_free_pages) && fmt_rd_zeros(body, sizeof root->reserved_240) &&
              base_rd_u64le(body, &root->freed_runs) && base_rd_u64le(body, &root->txn_id_bound) &&
              base_rd_u64le(body, &root->outcome_floor_txn) && fmt_rd_zeros(body, sizeof root->reserved_296) &&
              base_rd_u16le(body, &root->n_pins) && fmt_rd_zeros(body, sizeof root->n_pins_pad) &&
              fmt_rd_zeros(body, sizeof root->reserved_304) && base_rd_u64le(body, &root->maint_reserve_pages) &&
              base_rd_u64le(body, &root->created_wall_ns) && base_rd_u64le(body, &root->written_wall_ns) &&
              fmt_rd_copy(body, root->writer_version, sizeof root->writer_version) &&
              fmt_rd_zeros(body, sizeof root->reserved_368);
    for (uint32_t i = 0; i < FMT_DURABLE_PINS; i++) ok = ok && pin_decode(body, &root->pins[i]);
    return ok && base_rd_u64le(body, &root->floor_hold_csn) && base_rd_u64le(body, &root->corruption_page) &&
           fmt_rd_zeros(body, FMT_ROOT_BODY_CRC_OFFSET - sizeof(struct fmt_root));
}

static const char root_reserved[] = "root: reserved byte not zero or tree reference invalid";

/* Whether page_id may have been handed out by the space map: such pages lie after the log run and inside file_pages.
 * Page id 0 means none. */
static bool page_handed_out(const struct fmt_root *root, uint64_t page_id)
{
    return page_id == 0 || (page_id >= root->log_start_page + root->log_blocks && page_id < root->file_pages);
}

static bool references_inside(const struct fmt_root *root)
{
    bool inside = page_handed_out(root, root->meta.root.page_id) && page_handed_out(root, root->delta.root.page_id) &&
                  page_handed_out(root, root->sm_root.page_id);
    for (uint32_t i = 0; i < root->n_pins; i++)
        inside = inside && page_handed_out(root, root->pins[i].meta.root.page_id) &&
                 page_handed_out(root, root->pins[i].delta.root.page_id);
    return inside;
}

/* Text followed by zeros, so the field has a single byte form. */
static bool writer_version_valid(const char version[static 32])
{
    uint32_t i = 0;
    while (i < 32 && (unsigned char)version[i] >= 0x20 && (unsigned char)version[i] <= 0x7E) i++;
    while (i < 32 && version[i] == 0) i++;
    return i == 32;
}

/* The body rules that do not need the file size, shared by the decoder and the encoder; returns the broken rule, or
 * nullptr. Each bound keeps the later sums and products below 2^64. */
static const char *root_rule(const struct fmt_root *root)
{
    static const struct fmt_durable_pin no_pin;
    if (root->flags != 0) return root_reserved;
    if (root->file_pages > FMT_SM_PAGES_MAX) return "root: file_pages beyond the largest file";
    if (root->generation > FMT_EPOCH_MAX) return "root: generation beyond the largest generation";
    if (root->epoch > FMT_EPOCH_MAX) return "root: epoch beyond the largest epoch";
    if (root->catalog_version > FMT_EPOCH_MAX) return "root: catalog_version beyond the largest version";
    if (root->log_epoch > FMT_EPOCH_MAX) return "root: log_epoch beyond the largest epoch";
    if (root->ckpt_csn > FMT_ID_SPACE_MAX) return "root: ckpt_csn beyond the id space";
    if (root->txn_id_bound > FMT_ID_SPACE_MAX) return "root: txn_id_bound beyond the id space";
    if (root->log_start_page != FMT_LOG_RUN_OFFSET / FMT_PAGE_SIZE) return "root: log_start_page";
    if (root->log_blocks < FMT_LOG_BYTES_MIN / FMT_PAGE_SIZE || root->log_blocks > FMT_LOG_BYTES_MAX / FMT_PAGE_SIZE)
        return "root: log_blocks outside the log size limits";
    if (root->log_start_page + root->log_blocks > root->file_pages) return "root: log run beyond file_pages";
    if (root->sm_height == 0 || root->sm_height > FMT_SM_HEIGHT_MAX) return "root: sm_height";
    if (root->n_pins > FMT_DURABLE_PINS) return "root: n_pins";
    if (!references_inside(root)) return "root: page reference in the slot or log area or beyond file_pages";
    for (uint32_t i = root->n_pins; i < FMT_DURABLE_PINS; i++)
        if (memcmp(&root->pins[i], &no_pin, sizeof no_pin) != 0) return "root: pin past n_pins not zero";
    if (!writer_version_valid(root->writer_version)) return "root: writer_version not printable ASCII then zero padded";
    return nullptr;
}

cn_status fmt_root_decode(base_cursor input, uint64_t file_size, struct fmt_root *out, struct base_error *err)
{
    *out = (struct fmt_root){0};
    cn_status status = fmt_prologue_check(input, &out->prologue);
    if (status == CN_ERR_FORMAT_VERSION)
        return root_refuse(out, err, status, "root: unknown format_major or feature_incompat bit");
    if (status == CN_ERR_FORMAT_FEATURE) return root_refuse(out, err, status, "root: unsupported page_size");
    if (status != CN_OK) return root_refuse(out, err, status, "root: prologue magic, checksum or reserved bytes");
    if (base_cursor_remaining(&input) < FMT_ROOT_BYTES)
        return root_refuse(out, err, CN_ERR_CORRUPT_ROOT, "root: slot shorter than the root record");

    const uint8_t *rec = input.p;
    base_cursor crc_field = {rec + FMT_ROOT_BODY_CRC_OFFSET, rec + FMT_ROOT_BYTES};
    uint32_t body_crc = 0;
    bool ok = base_rd_u32le(&crc_field, &body_crc);
    CN_ASSERT(ok);
    uint32_t body_bytes = FMT_ROOT_BODY_CRC_OFFSET - FMT_PROLOGUE_BYTES;
    if (body_crc != base_crc32c(out->prologue.prologue_crc, rec + FMT_PROLOGUE_BYTES, body_bytes))
        return root_refuse(out, err, CN_ERR_CORRUPT_ROOT, "root: body checksum");
    base_cursor body = {rec + FMT_PROLOGUE_BYTES, rec + FMT_ROOT_BODY_CRC_OFFSET};
    if (!root_body_decode(&body, out)) return root_refuse(out, err, CN_ERR_CORRUPT_ROOT, root_reserved);
    base_cursor slot_tail = {rec + FMT_ROOT_BYTES, input.end};
    if (!fmt_rd_zeros(&slot_tail, base_cursor_remaining(&slot_tail)))
        return root_refuse(out, err, CN_ERR_CORRUPT_ROOT, "root: slot byte after the root record not zero");
    const char *rule = root_rule(out);
    if (rule != nullptr) return root_refuse(out, err, CN_ERR_CORRUPT_ROOT, rule);
    if (out->file_pages * FMT_PAGE_SIZE > file_size)
        return root_refuse(out, err, CN_ERR_CORRUPT_ROOT, "root: file_pages beyond the file size");
    return CN_OK;
}

bool fmt_root_encode(const struct fmt_root *root, uint8_t rec[FMT_ROOT_BYTES])
{
    const struct fmt_prologue *prologue = &root->prologue;
    if (prologue->magic != FMT_ROOT_MAGIC || prologue_status(prologue) != CN_OK || root_rule(root) != nullptr)
        return false;
    prologue_write(prologue, rec);
    base_wcursor cur = {rec + FMT_PROLOGUE_BYTES, rec + FMT_ROOT_BYTES};
    uint32_t prologue_crc = base_crc32c(0, rec, PROLOGUE_CRC_OFFSET);
    bool ok = base_wr_u64le(&cur, root->generation) && base_wr_u64le(&cur, root->epoch) &&
              base_wr_u64le(&cur, root->ckpt_csn) && base_wr_u64le(&cur, root->file_pages) &&
              base_wr_u64le(&cur, root->catalog_version) && base_wr_u64le(&cur, root->log_epoch) &&
              base_wr_u64le(&cur, root->log_start_page) && base_wr_u32le(&cur, root->log_blocks) &&
              base_wr_u32le(&cur, root->flags) && fmt_tree_ref_encode(&root->meta, &cur) &&
              fmt_tree_ref_encode(&root->delta, &cur) && fmt_pref_encode(&root->sm_root, &cur) &&
              base_wr_u8(&cur, root->sm_height) && fmt_wr_zeros(&cur, sizeof root->sm_height_pad) &&
              base_wr_u64le(&cur, root->sm_free_pages) && fmt_wr_zeros(&cur, sizeof root->reserved_240) &&
              base_wr_u64le(&cur, root->freed_runs) && base_wr_u64le(&cur, root->txn_id_bound) &&
              base_wr_u64le(&cur, root->outcome_floor_txn) && fmt_wr_zeros(&cur, sizeof root->reserved_296) &&
              base_wr_u16le(&cur, root->n_pins) &&
              fmt_wr_zeros(&cur, sizeof root->n_pins_pad + sizeof root->reserved_304) &&
              base_wr_u64le(&cur, root->maint_reserve_pages) && base_wr_u64le(&cur, root->created_wall_ns) &&
              base_wr_u64le(&cur, root->written_wall_ns) &&
              base_wr_bytes(&cur, (const uint8_t *)root->writer_version, sizeof root->writer_version) &&
              fmt_wr_zeros(&cur, sizeof root->reserved_368);
    for (uint32_t i = 0; i < FMT_DURABLE_PINS; i++) ok = ok && pin_encode(&root->pins[i], &cur);
    ok = ok && base_wr_u64le(&cur, root->floor_hold_csn) && base_wr_u64le(&cur, root->corruption_page) &&
         fmt_wr_zeros(&cur, FMT_ROOT_BODY_CRC_OFFSET - sizeof(struct fmt_root)) &&
         base_wr_u32le(
             &cur, base_crc32c(prologue_crc, rec + FMT_PROLOGUE_BYTES, FMT_ROOT_BODY_CRC_OFFSET - FMT_PROLOGUE_BYTES));
    CN_ASSERT(!ok || cur.p == cur.end);
    return ok;
}
