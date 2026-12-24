/* libFuzzer: CSV records under the dialect that the first byte picks. Records found in any cut of the input are the
 * same, unescaping never yields more content than it read, and a record fed in pieces gives the same fields. */
#include "io_csv.h"

#include <string.h>

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

enum { BYTES_MAX = 1 << 16 };

/* The decoded fields of one record, end to end, and where each ends. */
struct fields {
    uint8_t bytes[BYTES_MAX];
    uint32_t ends[BYTES_MAX];
    uint32_t len;
    uint32_t count;
    uint32_t quoted;
};

static struct fields g_whole;
static struct fields g_fed;

struct field_count {
    const struct io_csv_dialect *dialect;
    uint64_t total;
};

static cn_status count_field(void *ctx, cn_slice content, uint32_t decoded_len, bool quoted)
{
    struct field_count *count = ctx;
    CN_ASSERT(decoded_len <= content.len && (quoted || decoded_len == content.len));
    if (quoted)
        io_csv_unescape(count->dialect, content, g_whole.bytes + g_whole.len);
    else
        memcpy(g_whole.bytes + g_whole.len, content.ptr, content.len);
    g_whole.len += decoded_len;
    g_whole.quoted += quoted ? 1 : 0;
    g_whole.ends[g_whole.count++] = g_whole.len;
    count->total += decoded_len + 1;
    return CN_OK;
}

static cn_status fed_piece(void *, cn_slice content)
{
    CN_ASSERT(content.len > 0 && g_fed.len + content.len <= BYTES_MAX);
    memcpy(g_fed.bytes + g_fed.len, content.ptr, content.len);
    g_fed.len += (uint32_t)content.len;
    return CN_OK;
}

static cn_status fed_end(void *, uint32_t decoded_len, bool quoted)
{
    CN_ASSERT(decoded_len == g_fed.len - (g_fed.count == 0 ? 0 : g_fed.ends[g_fed.count - 1]));
    g_fed.quoted += quoted ? 1 : 0;
    g_fed.ends[g_fed.count++] = g_fed.len;
    return CN_OK;
}

/* The record at bytes, fed in pieces whose sizes its own bytes pick. Gives what it found and how far it went. */
static uint8_t feed_record(const struct io_csv_dialect *dialect, const uint8_t *bytes, uint32_t n, uint32_t *taken)
{
    struct io_csv_stream stream = {0};
    g_fed.len = g_fed.count = g_fed.quoted = 0;
    uint32_t off = 0;
    uint32_t want = 1;
    for (;;) {
        uint32_t give = n - off < want ? n - off : want;
        uint32_t used = 0;
        uint8_t found = 0;
        const char *reason = nullptr;
        CN_ASSERT(io_csv_stream_feed(dialect, &stream, bytes + off, give, off + give == n, fed_piece, fed_end, nullptr,
                                     &used, &found, &reason) == CN_OK);
        CN_ASSERT(used <= give);
        off += used;
        if (found != IO_CSV_MORE) {
            *taken = off;
            return found;
        }
        CN_ASSERT(off + give - used < n);
        // A CR left at the end needs the byte that follows it in the next piece.
        want = 1 + bytes[off - (off > 0 ? 1 : 0)] % 9;
        if (want <= give - used) want = give - used + 1;
    }
}

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static uint8_t bytes[BYTES_MAX];
    if (size < 1 || size > sizeof(bytes)) return 0;
    struct io_options options = {.escape = (data[0] & 1) != 0 ? (uint32_t)'\\' : 0,
                                 .comment = (data[0] & 2) != 0 ? '#' : 0,
                                 .delimiter = (data[0] & 4) != 0 ? '\t' : 0};
    struct io_csv_dialect dialect;
    struct base_error error = {0};
    CN_ASSERT(io_csv_dialect_from(&options, IO_FMT_CSV, &dialect, &error) == CN_OK);
    uint32_t n = (uint32_t)size - 1;
    memcpy(bytes, data + 1, n);
    for (uint32_t pos = 0; pos < n;) {
        uint32_t len = 0;
        const char *reason = nullptr;
        uint8_t found = io_csv_find(&dialect, bytes + pos, n - pos, true, &len, &reason);
        CN_ASSERT(found != IO_CSV_MORE && len <= n - pos);
        uint32_t taken = 0;
        g_whole.len = g_whole.count = g_whole.quoted = 0;
        uint8_t fed = feed_record(&dialect, bytes + pos, n - pos, &taken);
        CN_ASSERT(fed == found);
        if (found == IO_CSV_BAD) break;
        CN_ASSERT(taken == len);
        CN_ASSERT(len > 0);
        // A cut inside the record asks for more and never finds a shorter record.
        uint32_t shorter = 0;
        if (len > 1) {
            uint8_t cut = io_csv_find(&dialect, bytes + pos, len - 1, false, &shorter, &reason);
            CN_ASSERT(cut == IO_CSV_MORE || cut == IO_CSV_BAD);
        }
        if (found == IO_CSV_RECORD) {
            struct field_count count = {.dialect = &dialect};
            CN_ASSERT(io_csv_fields(&dialect, bytes + pos, len, count_field, &count) == CN_OK);
            CN_ASSERT(count.total <= len + 1);
            CN_ASSERT(g_fed.count == g_whole.count && g_fed.len == g_whole.len && g_fed.quoted == g_whole.quoted);
            CN_ASSERT(memcmp(g_fed.bytes, g_whole.bytes, g_whole.len) == 0);
            CN_ASSERT(memcmp(g_fed.ends, g_whole.ends, g_whole.count * sizeof(uint32_t)) == 0);
        }
        pos += len;
    }
    return 0;
}
