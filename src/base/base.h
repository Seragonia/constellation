/* Layer 0: status codes, errors, byte cursors, LEB128, narrowing, checksums, UTF-8, keyed hashing, byte sources. */
#ifndef CN_BASE_H
#define CN_BASE_H

#include <stdatomic.h>
#include <stdckdint.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static_assert(ATOMIC_LLONG_LOCK_FREE == 2);

typedef uint32_t cn_status;

#define CN_OK      0u
#define CN_EOF     1u
#define CN_PENDING 2u
#define CN_WAIT    3u
#define CN_MISS    4u
/* exec-private: an operator asked for one of its sub-plans. It never leaves exec. */
#define CN_CALL 5u

#define CN_ERR_LOCKED             101u
#define CN_ERR_ALREADY_OPEN       102u
#define CN_ERR_RUNTIME_MISMATCH   103u
#define CN_ERR_NOT_LOCAL          104u
#define CN_ERR_FS_UNVERIFIED      105u
#define CN_ERR_SECTOR_SIZE        106u
#define CN_ERR_UNSUPPORTED_DEVICE 107u
#define CN_ERR_FORMAT_VERSION     108u
#define CN_ERR_FORMAT_FEATURE     109u
#define CN_ERR_CORRUPT_ROOT       110u
#define CN_ERR_CORRUPT_LOG        111u
#define CN_ERR_CORRUPT_PAGE       112u
#define CN_ERR_CORRUPT_TRUNCATED  113u
#define CN_ERR_RECOVERY_REQUIRED  114u
#define CN_ERR_LIMIT_TOO_SMALL    115u
#define CN_ERR_OS_COMMIT          116u
#define CN_ERR_NO_ENTROPY         117u
#define CN_ERR_IO                 118u
#define CN_ERR_FILE_EXISTS        119u

#define CN_ERR_MEMORY_LIMIT  201u
#define CN_ERR_TEMP_FULL     202u
#define CN_ERR_CORRUPT_TEMP  203u
#define CN_ERR_DISK_FULL     204u
#define CN_ERR_BUSY          205u
#define CN_ERR_RESULT_CREDIT 206u
#define CN_ERR_CATALOG_FULL  207u
#define CN_ERR_ID_SPACE      208u

#define CN_ERR_CONFLICT         301u
#define CN_ERR_SERIALIZATION    302u
#define CN_ERR_TXN_ABORTED      303u
#define CN_ERR_SNAPSHOT_EXPIRED 304u
#define CN_COMMIT_UNKNOWN       305u
#define CN_ERR_IO_HALTED        306u
#define CN_ERR_FOREIGN_TOKEN    307u

#define CN_ERR_SYNTAX             401u
#define CN_ERR_SEMANTIC           402u
#define CN_ERR_TYPE               403u
#define CN_ERR_ARGUMENT           404u
#define CN_ERR_CONSTRAINT         405u
#define CN_ERR_ENTITY_NOT_FOUND   406u
#define CN_ERR_UNSUPPORTED        407u
#define CN_ERR_UNKNOWN_ZONE       408u
#define CN_ERR_INDEX_VERSION      409u
#define CN_ERR_JOB_VERSION        410u
#define CN_ERR_CANCELLED          411u
#define CN_ERR_FILE_ACCESS_DENIED 412u

#define CN_ERR_HANDLE_CLOSED        501u
#define CN_ERR_MISUSE               502u
#define CN_ERR_FORKED               503u
#define CN_ERR_BUSY_CONNECTION      504u
#define CN_ERR_ARROW_SCHEMA         505u
#define CN_ERR_TYPE_UNREPRESENTABLE 506u
#define CN_ERR_NOT_ALLOWED          507u

#define CN_ERR_IMPORT_CORRUPT    601u
#define CN_ERR_IMPORT_LIMIT      602u
#define CN_ERR_EXPORT_LOSSY      603u
#define CN_ERR_UNSUPPORTED_RDF12 604u

/* Answered inside the engine, never returned to the host. */
#define CN_ERR_NO_GRANT  801u
#define CN_ERR_NO_FRAME  802u
#define CN_ERR_LOG_FULL  803u
#define CN_ERR_NOT_FOUND 804u

#define CN_ERR_INTERNAL 901u
/* 990 is reserved for LANG_YIELD, which is private to lang. It is defined in lang.h and never leaves
 * lang_compile_step. */

#define CN_PHASE_COMPILE 1u
#define CN_PHASE_RUNTIME 2u
#define CN_PHASE_COMMIT  3u
#define CN_PHASE_OPEN    4u

#define CN_DETAIL_NOT_REGULAR 1u /* with CN_ERR_FILE_ACCESS_DENIED */

/* What a refused statement's diagnostics name, cn_error_kind. */
#define CN_DIAG_SYNTAX       1u
#define CN_DIAG_UNKNOWN_NAME 2u
#define CN_DIAG_TYPE         3u
#define CN_DIAG_ARGUMENTS    4u
#define CN_DIAG_UNSUPPORTED  5u
#define CN_DIAG_NOT_ALLOWED  6u
#define CN_DIAG_OTHER        7u

#define CN_TRY(expr)                                                                                                   \
    do {                                                                                                               \
        cn_status cn_try_status = (expr);                                                                              \
        if (cn_try_status != CN_OK) return cn_try_status;                                                              \
    } while (0)

/* A debug build names the failed assert on stderr before it traps. */
#ifdef NDEBUG
#define CN_ASSERT(cond)                                                                                                \
    do {                                                                                                               \
        if (!(cond)) __builtin_trap();                                                                                 \
    } while (0)
#else
[[noreturn]] void base_assert_fail(const char *file, int line);
#define CN_ASSERT(cond)                                                                                                \
    do {                                                                                                               \
        if (!(cond)) base_assert_fail(__FILE__, __LINE__);                                                             \
    } while (0)
#endif

typedef struct cn_slice {
    const uint8_t *ptr;
    uint64_t len;
} cn_slice;

enum {
    BASE_ERROR_MESSAGE_BYTES = 403,
    BASE_LANGUAGE_CODE_BYTES = 64,
    BASE_DIAG_NAME_BYTES = 64,
    BASE_DIAG_SUGGESTIONS = 3
};

/* Kept in the connection or statement. The api copies it into the caller's cn_error with memcpy, never a cast. */
struct base_error {
    uint64_t position;
    int64_t os_error;
    cn_status code;
    uint32_t detail;
    uint32_t phase;
    uint8_t token[32];
    char language_code[BASE_LANGUAGE_CODE_BYTES]; /* the longest TCK name is 49 bytes */
    char message[BASE_ERROR_MESSAGE_BYTES];
    /* Diagnostics: names[0] is the offending name, and names[1..] are the suggestions, closest first. */
    uint8_t diag_kind;
    uint8_t name_len;
    uint8_t suggestion_count;
    uint8_t suggestion_len[BASE_DIAG_SUGGESTIONS];
    uint8_t pad[3];
    uint8_t names[1 + BASE_DIAG_SUGGESTIONS][BASE_DIAG_NAME_BYTES];
};
static_assert(sizeof(struct base_error) == 792 && alignof(struct base_error) <= 8);

/* Returns code. Clears err (may be nullptr) and sets code, detail and message. message is borrowed NUL-terminated
 * UTF-8, may be nullptr, and is cut to 402 bytes on a character boundary. position becomes UINT64_MAX. Never allocates.
 * Any thread. */
cn_status base_error_set(struct base_error *err, cn_status code, uint32_t detail, const char *message);

/* Sets the diagnostics kind (CN_DIAG_*) and the offending name, and drops the suggestions. A name, here and in
 * base_error_suggest, is kept as its longest prefix of at most 64 bytes that ends on a UTF-8 character boundary; only
 * its first 65 bytes are read, so name may be a prefix of a longer name with len the whole length. err may be
 * nullptr. Any thread. */
void base_error_set_diag(struct base_error *err, uint8_t kind, cn_slice name);
/* Appends a suggestion; ignored after the third. */
void base_error_suggest(struct base_error *err, cn_slice name);

/* read_at gets its own source, so a source copied by value stays whole: it never points at itself or at a caller's
 * descriptor. */
struct base_src {
    uint64_t len;
    cn_status (*read_at)(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n);
    void *ctx;
};

/* Returns a source reading bytes->ptr[0, bytes->len). It copies the pointer and length, so the cn_slice itself may end
 * at once, but the bytes it points at must outlive the source. read_at sets *n to min(cap, len - off), traps on off >
 * len, and returns only CN_OK. Any thread. */
struct base_src base_src_slice(const cn_slice *bytes);

/* RFC 3986 reference resolution (5.2) over sources of any length. The result is pieces of ref, of base and of a "/",
 * pushed on the caller's stack in order, so the stack holds them bottom to top once it returns. remove_dot_segments
 * pops the pieces of a segment it drops, and never pops a piece it did not push in that call. */
enum : uint8_t { BASE_IRI_REF, BASE_IRI_BASE, BASE_IRI_SLASH };
struct base_iri_piece {
    uint64_t start, end;
    uint8_t from;
    bool segment; /* the first piece of a path segment */
    uint8_t pad[6];
};
struct base_iri_stack {
    cn_status (*push)(void *ctx, const struct base_iri_piece *piece);
    cn_status (*pop)(void *ctx, struct base_iri_piece *piece);
    void *ctx;
};
/* Whether ref has a scheme. */
cn_status base_iri_absolute(const struct base_src *ref, bool *absolute);
/* *len is the length of the resolved IRI. base is used only when ref has no scheme. */
cn_status base_iri_resolve(const struct base_src *ref, const struct base_src *base, const struct base_iri_stack *stack,
                           uint64_t *len);

/* Borrowed for the statement or task. The owners are the modules that made each object. */
struct mem_runtime;
struct tmp_space;
struct buf_pool;
/* An observation event, with the layout of the public cn_event. The api copies it with memcpy. */
struct base_event {
    uint8_t version, kind;
    uint16_t outcome;
    uint32_t source;
    uint64_t exec_id, time_ns, counters[5];
};

enum { BASE_EVENT_SLOTS = 910 };
/* The kinds, equal to CN_EVENT_*. */
enum : uint8_t {
    BASE_EVENT_STMT_END = 1,
    BASE_EVENT_GRANT_WAIT = 2,
    BASE_EVENT_SPILL = 3,
    BASE_EVENT_COMMIT = 4,
    BASE_EVENT_CHECKPOINT = 5,
};

struct base_event_slot {
    _Atomic uint64_t seq; /* 2h + 1 while event h is written, 2h + 2 once it is whole */
    _Atomic uint64_t words[8];
};

/* One database's ring, one slab. */
struct base_events {
    _Atomic uint64_t head;   /* events taken by emitters */
    _Atomic uint64_t cursor; /* the next event a reader returns */
    struct base_event_slot slots[BASE_EVENT_SLOTS];
};

/* A statement's running totals for its STMT_END and PROFILE: database pages read, temp bytes written and temp bytes
 * read. */
enum : uint32_t { BASE_OBS_PAGES_READ, BASE_OBS_TEMP_WRITTEN, BASE_OBS_TEMP_READ, BASE_OBS_COUNTERS };
struct base_obs {
    _Atomic uint64_t n[BASE_OBS_COUNTERS];
};
/* The statement whose turn this thread runs, set by the api around each turn, or nullptr outside one. buf and tmp count
 * there, because a page read or a temp write is charged to the statement whose turn caused it. */
extern thread_local struct base_obs *base_obs_now;
static inline void base_obs_add(uint32_t which, uint64_t n)
{
    struct base_obs *obs = base_obs_now;
    if (obs != nullptr) atomic_fetch_add_explicit(&obs->n[which], n, memory_order_relaxed);
}

void base_events_init(struct base_events *events);
/* Any thread, after leaving its critical section; never waits, allocates or fails. A full or contended slot drops the
 * event, which the next read counts in lost. events may be nullptr: nothing is emitted. */
void base_event_emit(struct base_events *events, const struct base_event *event);
/* Any thread, never blocks. Copies up to cap whole events, each to one reader only, and counts in *lost the events
 * dropped or overwritten since the previous read. */
void base_events_read(struct base_events *events, struct base_event *out, uint32_t cap, uint32_t *n, uint64_t *lost);

/* The changes a statement made, which cn_result_summary reports. */
enum base_count : uint8_t {
    BASE_NODES_CREATED,
    BASE_NODES_DELETED,
    BASE_RELS_CREATED,
    BASE_RELS_DELETED,
    BASE_PROPS_SET,
    BASE_LABELS_ADDED,
    BASE_LABELS_REMOVED,
    BASE_TRIPLES_ADDED,
    BASE_TRIPLES_REMOVED,
    BASE_COUNTS
};

struct run_ctx {
    struct mem_runtime *runtime;
    uint16_t account;
    struct tmp_space *temp;
    struct buf_pool *pool;
    const _Atomic(uint32_t) *cancel;
    struct base_error *error;
    struct base_events *events; /* the database's ring; nullptr: no emission */
};

/* Little-endian and big-endian integers at any address, one load or store each. Every platform is little-endian. */
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);
static inline uint64_t base_le64(const uint8_t *from)
{
    uint64_t value;
    memcpy(&value, from, sizeof value);
    return value;
}
static inline uint32_t base_le32(const uint8_t *from)
{
    uint32_t value;
    memcpy(&value, from, sizeof value);
    return value;
}
static inline uint64_t base_be64(const uint8_t *from)
{
    return __builtin_bswap64(base_le64(from));
}
static inline uint32_t base_be32(const uint8_t *from)
{
    return __builtin_bswap32(base_le32(from));
}
static inline void base_put_le64(uint8_t *to, uint64_t value)
{
    memcpy(to, &value, sizeof value);
}
static inline void base_put_le32(uint8_t *to, uint32_t value)
{
    memcpy(to, &value, sizeof value);
}
static inline void base_put_be64(uint8_t *to, uint64_t value)
{
    base_put_le64(to, __builtin_bswap64(value));
}
static inline void base_put_be32(uint8_t *to, uint32_t value)
{
    base_put_le32(to, __builtin_bswap32(value));
}
/* The low n bytes of an integer, n at most 8. */
static inline uint64_t base_le_n(const uint8_t *from, uint32_t n)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < n; i++) value |= (uint64_t)from[i] << (8 * i);
    return value;
}
static inline void base_put_le_n(uint8_t *to, uint64_t value, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) to[i] = (uint8_t)(value >> (8 * i));
}

/* Division and remainder rounded toward negative infinity, for a positive divisor. */
static inline int64_t base_floor_div(int64_t value, int64_t divisor)
{
    return value / divisor - (value % divisor < 0);
}
static inline int64_t base_floor_mod(int64_t value, int64_t divisor)
{
    const int64_t rest = value % divisor;
    return rest < 0 ? rest + divisor : rest;
}

typedef struct base_cursor {
    const uint8_t *p;
    const uint8_t *end;
} base_cursor;

typedef struct base_wcursor {
    uint8_t *p;
    uint8_t *end;
} base_wcursor;

/* base_cursor_remaining, base_wcursor_remaining: the number of bytes left before end. Any thread. */
static inline size_t base_cursor_remaining(const base_cursor *cur)
{
    return (size_t)(cur->end - cur->p);
}
static inline size_t base_wcursor_remaining(const base_wcursor *cur)
{
    return (size_t)(cur->end - cur->p);
}

/* base_rd_u8, base_rd_u16le, base_rd_u32le, base_rd_u32be, base_rd_u64le, base_rd_u64be: true with the value in *out
 * and the cursor past it. False with *out zero and the cursor unchanged when too few bytes remain. Any thread. */
[[nodiscard]] static inline bool base_rd_u8(base_cursor *cur, uint8_t *out)
{
    *out = 0;
    if (cur->p == cur->end) return false;
    *out = *cur->p++;
    return true;
}

[[nodiscard]] static inline bool base_rd_u16le(base_cursor *cur, uint16_t *out)
{
    *out = 0;
    if (base_cursor_remaining(cur) < 2) return false;
    *out = (uint16_t)(cur->p[0] | cur->p[1] << 8);
    cur->p += 2;
    return true;
}

[[nodiscard]] static inline bool base_rd_u32le(base_cursor *cur, uint32_t *out)
{
    *out = 0;
    if (base_cursor_remaining(cur) < 4) return false;
    *out = base_le32(cur->p);
    cur->p += 4;
    return true;
}

[[nodiscard]] static inline bool base_rd_u32be(base_cursor *cur, uint32_t *out)
{
    *out = 0;
    if (base_cursor_remaining(cur) < 4) return false;
    *out = __builtin_bswap32(base_le32(cur->p));
    cur->p += 4;
    return true;
}

[[nodiscard]] static inline bool base_rd_u64le(base_cursor *cur, uint64_t *out)
{
    *out = 0;
    if (base_cursor_remaining(cur) < 8) return false;
    *out = base_le64(cur->p);
    cur->p += 8;
    return true;
}

[[nodiscard]] static inline bool base_rd_u64be(base_cursor *cur, uint64_t *out)
{
    *out = 0;
    if (base_cursor_remaining(cur) < 8) return false;
    *out = base_be64(cur->p);
    cur->p += 8;
    return true;
}

/* Borrows the next n bytes of the cursor's buffer into *out (nullptr on failure). False when fewer remain. Any
 * thread. */
[[nodiscard]] static inline bool base_rd_bytes(base_cursor *cur, uint64_t n, const uint8_t **out)
{
    *out = nullptr;
    if (base_cursor_remaining(cur) < n) return false;
    *out = cur->p;
    cur->p += n;
    return true;
}

/* Reads an unsigned LEB128 of at most 10 bytes. False, with *out zero and the cursor unchanged, when the input is
 * truncated, overflows 64 bits or is longer than the shortest encoding. Any thread. */
[[nodiscard]] static inline bool base_rd_leb128(base_cursor *cur, uint64_t *out)
{
    *out = 0;
    uint64_t value = 0;
    const uint8_t *next = cur->p;
    for (uint32_t shift = 0; shift < 64; shift += 7) {
        if (next == cur->end) return false;
        uint8_t byte = *next++;
        if (shift == 63 && byte > 1) return false;
        value |= (uint64_t)(byte & 0x7F) << shift;
        if (byte < 0x80) {
            if (byte == 0 && shift != 0) return false;
            *out = value;
            cur->p = next;
            return true;
        }
    }
    return false;
}

/* base_wr_u8, base_wr_u16le, base_wr_u32le, base_wr_u32be, base_wr_u64le, base_wr_u64be, base_wr_bytes, base_wr_leb128:
 * true with the bytes written and the cursor past them. False with nothing written when too little room remains. src is
 * borrowed for the call. Any thread. */
[[nodiscard]] static inline bool base_wr_u8(base_wcursor *cur, uint8_t value)
{
    if (cur->p == cur->end) return false;
    *cur->p++ = value;
    return true;
}

[[nodiscard]] static inline bool base_wr_u16le(base_wcursor *cur, uint16_t value)
{
    if (base_wcursor_remaining(cur) < 2) return false;
    cur->p[0] = (uint8_t)value;
    cur->p[1] = (uint8_t)(value >> 8);
    cur->p += 2;
    return true;
}

[[nodiscard]] static inline bool base_wr_u32le(base_wcursor *cur, uint32_t value)
{
    if (base_wcursor_remaining(cur) < 4) return false;
    memcpy(cur->p, &value, sizeof value);
    cur->p += 4;
    return true;
}

[[nodiscard]] static inline bool base_wr_u32be(base_wcursor *cur, uint32_t value)
{
    if (base_wcursor_remaining(cur) < 4) return false;
    value = __builtin_bswap32(value);
    memcpy(cur->p, &value, sizeof value);
    cur->p += 4;
    return true;
}

[[nodiscard]] static inline bool base_wr_u64le(base_wcursor *cur, uint64_t value)
{
    if (base_wcursor_remaining(cur) < 8) return false;
    base_put_le64(cur->p, value);
    cur->p += 8;
    return true;
}

[[nodiscard]] static inline bool base_wr_u64be(base_wcursor *cur, uint64_t value)
{
    if (base_wcursor_remaining(cur) < 8) return false;
    base_put_le64(cur->p, __builtin_bswap64(value));
    cur->p += 8;
    return true;
}

[[nodiscard]] static inline bool base_wr_bytes(base_wcursor *cur, const uint8_t *src, size_t n)
{
    if (base_wcursor_remaining(cur) < n) return false;
    if (n != 0) memcpy(cur->p, src, n);
    cur->p += n;
    return true;
}

/* The number of bytes in the shortest LEB128 encoding of value, 1 to 10. Any thread. */
static inline uint32_t base_leb128_size(uint64_t value)
{
    return (uint32_t)(64 - __builtin_clzll(value | 1) + 6) / 7;
}

[[nodiscard]] static inline bool base_wr_leb128(base_wcursor *cur, uint64_t value)
{
    uint32_t size = base_leb128_size(value);
    if (base_wcursor_remaining(cur) < size) return false;
    for (uint32_t i = 0; i < size; i++, value >>= 7) cur->p[i] = (uint8_t)((value & 0x7F) | (i + 1 < size ? 0x80 : 0));
    cur->p += size;
    return true;
}

/* true and *out is set to value if it fits in the type; false and *out is zeroed on loss. Any thread. */
[[nodiscard]] static inline bool base_narrow_u32(uint64_t value, uint32_t *out)
{
    *out = value <= UINT32_MAX ? (uint32_t)value : 0;
    return value <= UINT32_MAX;
}

/* CRC32C (Castagnoli) of bytes[0, n), continuing from crc. Start with 0, and base_crc32c(base_crc32c(0, a), b) is the
 * CRC of a then b. Uses the CPU instruction when the build target guarantees it. bytes is borrowed. Any thread. */
uint32_t base_crc32c(uint32_t crc, const uint8_t *bytes, size_t n);

/* The offset of the first byte of the first ill-formed UTF-8 sequence in bytes[0, n) (overlong, surrogate, above
 * U+10FFFF, bad or missing continuation), or n when all of it is well-formed. bytes is borrowed. Any thread. */
size_t base_utf8_check(const uint8_t *bytes, size_t n);

/* Drops from text[0, n) the bytes that are no whole UTF-8 character, such as half of the one a message was cut in, and
 * returns the length left. Any thread. */
size_t base_utf8_keep(char *text, size_t n);

/* Decodes the well-formed UTF-8 sequence at the start of bytes[0, n) into *code_point and returns its length, 1 to 4
 * bytes. Returns 0 with *code_point 0 when the sequence is ill-formed or cut by n (n may be 0). Any thread. */
size_t base_utf8_next(const uint8_t *bytes, size_t n, uint32_t *code_point);

/* The value of a hexadecimal digit of either case, -1 for any other value. Any thread. */
static inline int base_hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    return (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;
}

/* Writes the UTF-8 sequence of code_point (at most U+10FFFF, not a surrogate) to out and returns its length, 1 to 4.
 * Any thread. */
static inline uint32_t base_utf8_put(uint32_t code_point, uint8_t out[4])
{
    if (code_point < 0x80) {
        out[0] = (uint8_t)code_point;
        return 1;
    }
    if (code_point < 0x800) {
        out[0] = (uint8_t)(0xC0 | code_point >> 6);
        out[1] = (uint8_t)(0x80 | (code_point & 0x3Fu));
        return 2;
    }
    if (code_point < 0x10000) {
        out[0] = (uint8_t)(0xE0 | code_point >> 12);
        out[1] = (uint8_t)(0x80 | (code_point >> 6 & 0x3Fu));
        out[2] = (uint8_t)(0x80 | (code_point & 0x3Fu));
        return 3;
    }
    out[0] = (uint8_t)(0xF0 | code_point >> 18);
    out[1] = (uint8_t)(0x80 | (code_point >> 12 & 0x3Fu));
    out[2] = (uint8_t)(0x80 | (code_point >> 6 & 0x3Fu));
    out[3] = (uint8_t)(0x80 | (code_point & 0x3Fu));
    return 4;
}

/* Unicode 17.0.0 classes of a code point, from tables generated by tools/ucd_gen.py. False above U+10FFFF. Any
 * thread. */
bool base_ucd_is_xid_start(uint32_t code_point);
bool base_ucd_is_xid_continue(uint32_t code_point);
bool base_ucd_is_space(uint32_t code_point);
bool base_ucd_is_alphabetic(uint32_t code_point);
bool base_ucd_is_lowercase(uint32_t code_point);
bool base_ucd_is_uppercase(uint32_t code_point);
bool base_ucd_is_cased(uint32_t code_point);
bool base_ucd_is_case_ignorable(uint32_t code_point);
/* The simple case folding (statuses C and S). A code point without one folds to itself. Any thread. */
uint32_t base_ucd_fold(uint32_t code_point);
/* The full upper-case and lower-case mappings. Writes 1 to 3 code points to out and returns how many. A code point
 * without a mapping gives itself. Any thread. */
size_t base_ucd_upper(uint32_t code_point, uint32_t out[3]);
size_t base_ucd_lower(uint32_t code_point, uint32_t out[3]);
/* The general category (an index into the two-letter names, Cn when unlisted), the script (Unknown when unlisted) and
 * the block (UINT16_MAX in no block) of a code point, as the indexes that the _find functions return. Any thread. */
uint8_t base_ucd_category(uint32_t code_point);
uint16_t base_ucd_script(uint32_t code_point);
uint16_t base_ucd_block(uint32_t code_point);
/* The index of a name, or -1 when there is none: an exact two-letter general category name, a script's long or short
 * name, or a block name. Scripts and blocks match ignoring case, spaces, hyphens and underscores. Any thread. */
int base_ucd_category_find(const uint8_t *name, size_t len);
int base_ucd_script_find(const uint8_t *name, size_t len);
int base_ucd_block_find(const uint8_t *name, size_t len);
/* Normalization. The first gives the canonical combining class. The second writes the full canonical decomposition, or
 * with compat the compatibility one, to out and returns its length, Hangul syllables included (the code point itself
 * when it has none). The third gives the primary composite of two code points, 0 when they have none. Any thread. */
enum : uint32_t { BASE_UCD_DECOMPOSITION_MAX = 18 };
uint8_t base_ucd_class(uint32_t code_point);
size_t base_ucd_decompose(uint32_t code_point, bool compat, uint32_t out[BASE_UCD_DECOMPOSITION_MAX]);
uint32_t base_ucd_compose(uint32_t first, uint32_t second);

typedef struct base_siphash {
    uint64_t v0, v1, v2, v3;
    uint64_t tail;
    uint64_t len;
    uint32_t c_rounds, d_rounds;
    bool wide;
} base_siphash;

/* Starts SipHash-c-d under the 16-byte key (borrowed for the call), with a 128-bit output when wide. SipHash-2-4-128 is
 * c 2, d 4, wide, and the per-open table hash is c 1, d 3. Single owner of state. */
void base_siphash_init(base_siphash *state, const uint8_t key[16], uint32_t c_rounds, uint32_t d_rounds, bool wide);

/* Absorbs bytes[0, n), borrowed for the call. Feeding a message in any pieces gives the same hash. Single owner. */
void base_siphash_update(base_siphash *state, const uint8_t *bytes, size_t n);

/* Returns output bytes 0-7 as a little-endian integer and, when wide, stores bytes 8-15 in *high (which may be nullptr
 * otherwise). Leaves state unchanged. Single owner. */
uint64_t base_siphash_final(const base_siphash *state, uint64_t *high);

#endif
