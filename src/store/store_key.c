#include <string.h>

#include "store_internal.h"

void store_key_bytes(struct store_key *key, cn_slice bytes)
{
    CN_ASSERT(bytes.len <= STORE_DKEY_MAX - key->len);
    memcpy(key->b + key->len, bytes.ptr, bytes.len);
    key->len = (uint16_t)(key->len + bytes.len);
}

void store_key_u8(struct store_key *key, uint8_t val)
{
    store_key_bytes(key, (cn_slice){&val, 1});
}

void store_key_u16(struct store_key *key, uint16_t val)
{
    const uint8_t bytes[2] = {(uint8_t)(val >> 8), (uint8_t)val};
    store_key_bytes(key, (cn_slice){bytes, 2});
}

void store_key_u64(struct store_key *key, uint64_t val)
{
    uint8_t bytes[8];
    base_put_be64(bytes, val);
    store_key_bytes(key, (cn_slice){bytes, 8});
}

void store_key_tag(struct store_key *key, uint16_t tag)
{
    key->len = 0;
    store_key_u16(key, tag);
}

void store_key_ids(struct store_key *key, uint16_t tag, const uint64_t *ids, uint32_t n)
{
    store_key_tag(key, tag);
    for (uint32_t i = 0; i < n; i++) store_key_u64(key, ids[i]);
}

void store_key_prefix(struct store_key *key, uint16_t tag, uint64_t graph, uint64_t index)
{
    store_key_tag(key, tag);
    const uint32_t prefix = store_base_prefix(tag);
    if (prefix >= 10) store_key_u64(key, graph);
    if (prefix == 18) store_key_u64(key, index);
}

void store_key_kind(struct store_key *key, uint16_t tag, uint8_t kind, uint64_t id)
{
    store_key_tag(key, tag);
    store_key_u8(key, kind);
    store_key_u64(key, id);
}

uint16_t store_key_owner(struct store_key *key, const struct store_owner *owner)
{
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    const uint16_t tag = rel ? FMT_KS_OUT : FMT_KS_NODE;
    const uint64_t ids[] = {owner->graph, owner->node, owner->type, owner->dst, owner->rel_id};
    store_key_ids(key, tag, ids, rel ? 5 : 2);
    return tag;
}

uint16_t store_key_prop(struct store_key *key, const struct store_owner *owner, uint64_t prop)
{
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    const uint16_t tag = rel ? FMT_KS_EPROP : FMT_KS_NPROP;
    store_key_ids(key, tag, (const uint64_t[]){owner->graph, prop, rel ? owner->rel_id : owner->node}, 3);
    return tag;
}

void store_key_pmeta(struct store_key *key, const struct store_owner *owner)
{
    store_key_tag(key, FMT_KS_PMETA);
    store_key_u64(key, owner->graph);
    store_key_u8(key, owner->kind);
    store_key_u64(key, owner->kind == FMT_TAG_RELATIONSHIP ? owner->rel_id : owner->node);
}

void store_key_after(struct store_key *key)
{
    while (key->len > 0 && key->b[key->len - 1] == 0xFF) key->len--;
    CN_ASSERT(key->len > 0);
    key->b[key->len - 1]++;
}

void store_key_suffix(struct store_key *key, uint64_t writer, uint32_t stmt)
{
    store_key_u64(key, ~writer);
    uint8_t bytes[4];
    base_put_be32(bytes, ~stmt);
    store_key_bytes(key, (cn_slice){bytes, 4});
}

bool store_suffix_split(cn_slice delta_key, cn_slice *logical, uint64_t *writer, uint32_t *stmt)
{
    if (delta_key.len < 2 + FMT_VERSION_SUFFIX_BYTES || delta_key.len > STORE_DKEY_MAX) return false;
    uint32_t pos = (uint32_t)delta_key.len - FMT_VERSION_SUFFIX_BYTES;
    *logical = (cn_slice){delta_key.ptr, pos};
    *writer = ~base_be64(delta_key.ptr + pos);
    *stmt = ~base_be32(delta_key.ptr + pos + 8);
    return true;
}

uint32_t store_base_prefix(uint16_t tag)
{
    switch (tag) {
    case FMT_KS_KEY:
    case FMT_KS_FKEY: return 18;
    case FMT_KS_STATDELTA:
    case FMT_KS_HIST: return 10;
    case FMT_KS_CATALOG:
    case FMT_KS_NAMES:
    case FMT_KS_NAMEID:
    case FMT_KS_JOB:
    case FMT_KS_JOBSTATE:
    case FMT_KS_JOBOUT: return 2;
    default: break;
    }
    // Every LPG and RDF keyspace leads with the graph; the 0x04xx index keyspaces add their index.
    if (tag >> 8 == 0x04) return 18;
    CN_ASSERT(tag >> 8 == 0x01 || tag >> 8 == 0x02);
    return 10;
}

uint32_t store_col_bytes(uint16_t tag, uint32_t col)
{
    return col == 0 && (tag == FMT_KS_STATDELTA || tag == FMT_KS_FT_STAT) ? 1 : 8;
}

uint32_t store_base_key(uint16_t tag, bool packed, cn_slice rest, uint8_t *out)
{
    if (!packed) {
        memcpy(out, rest.ptr, rest.len);
        return (uint32_t)rest.len;
    }
    uint32_t pos = 0, len = 0;
    for (uint32_t col = 0; pos < rest.len; col++) {
        const uint32_t width = store_col_bytes(tag, col);
        // A narrow component widens to the u64 BE column; a cut wide one is already a BE prefix of its column.
        if (width < 8) {
            memset(out + len, 0, 8 - width);
            len += 8 - width;
        }
        const uint32_t take = rest.len - pos < width ? (uint32_t)rest.len - pos : width;
        memcpy(out + len, rest.ptr + pos, take);
        len += take;
        pos += take;
    }
    return len;
}

void store_key_treedir(struct store_key *key, uint16_t tag, uint64_t graph, uint64_t index)
{
    store_key_tag(key, FMT_KS_TREEDIR);
    store_key_u16(key, tag);
    store_key_u64(key, graph);
    store_key_u64(key, index);
}

int store_key_cmp(cn_slice lhs, cn_slice rhs)
{
    size_t n = lhs.len < rhs.len ? lhs.len : rhs.len;
    int cmp = n == 0 ? 0 : memcmp(lhs.ptr, rhs.ptr, n);
    if (cmp != 0) return cmp < 0 ? -1 : 1;
    return lhs.len == rhs.len ? 0 : lhs.len < rhs.len ? -1 : 1;
}
