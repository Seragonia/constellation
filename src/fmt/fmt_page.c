/* The page header, the page checksum and the header of a space-map leaf. */
#include "fmt_cursor.h"

static bool page_type_known(uint8_t page_type)
{
    switch (page_type) {
    case FMT_PAGE_INNER:
    case FMT_PAGE_LEAF_SLOTTED:
    case FMT_PAGE_LEAF_PACKED:
    case FMT_PAGE_LOB_DATA:
    case FMT_PAGE_SM_INDEX:
    case FMT_PAGE_SM_LEAF:
    case FMT_PAGE_TEMP_DATA:
    case FMT_PAGE_LOB_INDEX:
    case FMT_PAGE_TEMP_INDEX: return true;
    default: return false;
    }
}

/* The broken rule, or nullptr. No page flag is defined; only inner pages have a level, which is the height above the
 * leaves. */
static const char *page_hdr_rule(const struct fmt_page_hdr *hdr, uint32_t page_size)
{
    if (!page_type_known(hdr->page_type)) return "page: reserved page_type";
    if (hdr->flags != 0) return "page: flags not zero";
    if (hdr->page_type == FMT_PAGE_INNER ? hdr->level == 0 || hdr->level >= FMT_TREE_HEIGHT_MAX : hdr->level != 0)
        return "page: level not the page type's";
    // free_off is the offset of the unused gap, so it's between the end of the header and the end of the page.
    if (hdr->free_off < FMT_PAGE_HDR_BYTES || hdr->free_off > page_size) return "page: free_off outside the page body";
    return nullptr;
}

bool fmt_page_hdr_encode(const struct fmt_page_hdr *hdr, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = page_hdr_rule(hdr, FMT_PAGE_SIZE) == nullptr && base_wr_u32le(&cur, hdr->crc) &&
              base_wr_u8(&cur, hdr->page_type) && base_wr_u8(&cur, hdr->flags) && base_wr_u16le(&cur, hdr->level) &&
              base_wr_u64le(&cur, hdr->page_id) && base_wr_u64le(&cur, hdr->write_gen) &&
              base_wr_u32le(&cur, hdr->tree_id) && base_wr_u16le(&cur, hdr->n_entries) &&
              base_wr_u16le(&cur, hdr->free_off);
    return fmt_wr_commit(out, cur, ok);
}

cn_status fmt_page_check(const uint8_t *page, uint32_t page_size, uint32_t db_seed, struct fmt_page_hdr *out,
                         struct base_error *err)
{
    *out = (struct fmt_page_hdr){0};
    CN_ASSERT(page_size > FMT_PAGE_HDR_BYTES);
    base_cursor cur = {page, page + FMT_PAGE_HDR_BYTES};
    struct fmt_page_hdr hdr = {0};
    bool ok = base_rd_u32le(&cur, &hdr.crc) && base_rd_u8(&cur, &hdr.page_type) && base_rd_u8(&cur, &hdr.flags) &&
              base_rd_u16le(&cur, &hdr.level) && base_rd_u64le(&cur, &hdr.page_id) &&
              base_rd_u64le(&cur, &hdr.write_gen) && base_rd_u32le(&cur, &hdr.tree_id) &&
              base_rd_u16le(&cur, &hdr.n_entries) && base_rd_u16le(&cur, &hdr.free_off);
    CN_ASSERT(ok);
    const char *broken =
        hdr.crc != fmt_block_crc(page, page_size, db_seed) ? "page: checksum" : page_hdr_rule(&hdr, page_size);
    if (broken != nullptr) return base_error_set(err, CN_ERR_CORRUPT_PAGE, 0, broken);
    *out = hdr;
    return CN_OK;
}

void fmt_page_seal(uint8_t *page, uint32_t page_size, uint32_t db_seed)
{
    CN_ASSERT(page_size > FMT_PAGE_HDR_BYTES);
    base_wcursor cur = {page, page + sizeof(uint32_t)};
    bool ok = base_wr_u32le(&cur, fmt_block_crc(page, page_size, db_seed));
    CN_ASSERT(ok);
}

/* A leaf counts at most its own pages; first_free is FMT_SM_LEAF_PAGES when none is free. */
static bool sm_leaf_hdr_valid(const struct fmt_sm_leaf_hdr *hdr)
{
    return hdr->free_count <= FMT_SM_LEAF_PAGES && hdr->first_free <= FMT_SM_LEAF_PAGES;
}

bool fmt_sm_leaf_hdr_encode(const struct fmt_sm_leaf_hdr *hdr, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = sm_leaf_hdr_valid(hdr) && base_wr_u32le(&cur, hdr->free_count) && base_wr_u32le(&cur, hdr->first_free) &&
              fmt_wr_zeros(&cur, FMT_SM_LEAF_HDR_BYTES - 2 * sizeof(uint32_t));
    return fmt_wr_commit(out, cur, ok);
}

/* A hint above the page count of a leaf would let a pass expect pages that no leaf has. An entry without a child has
 * hint 0, so an empty entry has a single form. */
static bool sm_index_entry_valid(const struct fmt_sm_index_entry *entry)
{
    return entry->free_hint <= FMT_SM_LEAF_PAGES && (entry->child.page_id != 0 || entry->free_hint == 0);
}

bool fmt_sm_index_entry_encode(const struct fmt_sm_index_entry *entry, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok =
        sm_index_entry_valid(entry) && fmt_pref_encode(&entry->child, &cur) && base_wr_u16le(&cur, entry->free_hint);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_sm_index_entry_decode(base_cursor *input, struct fmt_sm_index_entry *out)
{
    *out = (struct fmt_sm_index_entry){0};
    base_cursor cur = *input;
    bool ok = fmt_pref_decode(&cur, &out->child) && base_rd_u16le(&cur, &out->free_hint) && sm_index_entry_valid(out);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

bool fmt_sm_leaf_hdr_decode(base_cursor *input, struct fmt_sm_leaf_hdr *out)
{
    *out = (struct fmt_sm_leaf_hdr){0};
    base_cursor cur = *input;
    bool ok = base_rd_u32le(&cur, &out->free_count) && base_rd_u32le(&cur, &out->first_free) &&
              sm_leaf_hdr_valid(out) && fmt_rd_zeros(&cur, FMT_SM_LEAF_HDR_BYTES - 2 * sizeof(uint32_t));
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}
