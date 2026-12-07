/* The byte form in which a stream bound with cn_bind_arrow_source reaches the arrow_c reader: written on the host
 * thread by the api layer from the caller's arrays, read on a worker from the source's staged copy. Integers are
 * little-endian. A header: the magic, the column count u32, then per column its name length u32, its name, its value
 * tag (FMT_TAG_NULL when its values vary) and its IO_COL_* flags. Then records, each starting with its kind byte:
 * IO_ARROW_ROW and one cell per column; IO_ARROW_REJECT, a row the engine cannot hold, and IO_ARROW_ERROR, which ends
 * the stream, each with a status u32, a column u32 (from 1, 0 for none), a reason length u16 and the reason; and
 * IO_ARROW_END. A cell is IO_ARROW_INLINE, a length u16 and one value encoding of at most FMT_INLINE_VALUE_MAX bytes,
 * or IO_ARROW_LONG, the value's tag, a length u64 and its encoding after the tag, the body of a large value. */
#ifndef CN_IO_ARROW_H
#define CN_IO_ARROW_H

#include <stdint.h>

#define IO_ARROW_MAGIC "CNARROW1"

enum : uint8_t { IO_ARROW_ROW = 1, IO_ARROW_REJECT, IO_ARROW_ERROR, IO_ARROW_END };
enum : uint8_t { IO_ARROW_INLINE = 1, IO_ARROW_LONG };
enum : uint32_t { IO_ARROW_MAGIC_BYTES = 8, IO_ARROW_REASON_MAX = 240, IO_ARROW_NAME_MAX = 1024 };

#endif
