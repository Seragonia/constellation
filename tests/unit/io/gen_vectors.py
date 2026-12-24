"""Writes the codec test vectors of tests/unit/io/data: each plain input and its compressed forms, made by pyarrow,
zstandard and the standard library, so the decoders are checked against independent encoders; and Parquet files of
every accepted type through each codec, page version and encoding, with their values as pyarrow reads them."""

import datetime
import decimal
import gzip
import random
import struct
import sys
import zlib
from pathlib import Path

import gen_nested
import gen_variant
import numpy
import pyarrow as pa
import pyarrow.parquet as pq
import zstandard

DATA = Path(__file__).resolve().parent / "data"
FAR = 70000  # beyond LZ4's 64 KiB window, so far repeats also cross temp extents
FAR_ODDS = 0.05


def plain(size, seed):
    """Words with repeats near and far, so matches reach across temp extents."""
    rng = random.Random(seed)
    words = [bytes(rng.choice(b"abcdefghij") for _ in range(rng.randint(1, 9))) for _ in range(400)]
    out = bytearray()
    while len(out) < size:
        if len(out) > FAR and rng.random() < FAR_ODDS:
            start = rng.randrange(0, len(out) - FAR)
            out += out[start : start + rng.randint(8, 3000)]
        else:
            out += rng.choice(words) + b" "
    return bytes(out[:size])


def compress(codec, data):
    return pa.Codec(codec).compress(data, asbytes=True)


def hadoop(data):
    out = bytearray()
    for i in range(0, len(data), 65536):
        piece = data[i : i + 65536]
        block = compress("lz4_raw", piece)
        out += struct.pack(">II", len(piece), len(block)) + block
    return bytes(out)


def csv_rows(count):
    """CSV rows with a BOM, quoted commas, doubled quotes, quoted line ends, CRLF and nulls; and their totals."""
    out = bytearray(b"\xef\xbb\xbfid,name,score,ok\r\n")
    name_bytes = nulls = 0
    for i in range(count):
        name = f"n{i}" * (i % 5 + 1)
        if i % 7 == 0:
            name += ', "q"'
        if i % 11 == 0:
            name += "\nline"
        if i % 13 == 0:
            field, nulls = "", nulls + 1
        else:
            field = '"' + name.replace('"', '""') + '"' if i % 7 == 0 or i % 11 == 0 else name
            name_bytes += len(name)
        score = "" if i % 17 == 0 else f"{i}.5"
        out += f"{i},{field},{score},{'true' if i % 2 else 'false'}\n".encode()
    return bytes(out), f"{count} {count * (count - 1) // 2} {name_bytes} {nulls}\n".encode()


PQ_ROWS = 2500
NULL_AT = 3  # the row in each cycle that holds a null
INLINE_MAX = 1000  # bytes of a value kept inline
INT32_BITS = 32
FUZZ_MAX_LEN = 4200  # -max_len of the ctest fuzz runs
LONG = 1500  # a string past the 1,000 bytes of an inline value


def pq_table():
    rng = random.Random(7)
    n = PQ_ROWS

    def maybe(i, value, every):
        return None if i % every == NULL_AT else value

    text = [
        maybe(i, ("é" + "x" * (LONG - 2)) if i % 500 == 1 else f"name {i % 300} \u00fc{i % 7}", 11) for i in range(n)
    ]
    epoch = datetime.date(1970, 1, 1)
    columns = {
        "i32": pa.array([maybe(i, rng.randint(-(2**31), 2**31 - 1), 7) for i in range(n)], pa.int32()),
        "i64": pa.array([rng.randint(-(2**63), 2**63 - 1) for i in range(n)], pa.int64()),
        "u8": pa.array([i % 256 for i in range(n)], pa.uint8()),
        "u32": pa.array([rng.randint(0, 2**32 - 1) for i in range(n)], pa.uint32()),
        "u64": pa.array([rng.randint(0, 2**64 - 1) for i in range(n)], pa.uint64()),
        "f32": pa.array([rng.uniform(-1e6, 1e6) for i in range(n)], pa.float32()),
        "f64": pa.array([maybe(i, rng.uniform(-1e300, 1e300), 5) for i in range(n)], pa.float64()),
        "f16": pa.array([numpy.float16(rng.uniform(-100, 100)) for i in range(n)], pa.float16()),
        "b": pa.array([maybe(i, i % 3 == 0, 13) for i in range(n)], pa.bool_()),
        "s": pa.array(text, pa.string()),
        "bin": pa.array([bytes([i % 256, 7, 0, 255]) * (1 + i % 5) for i in range(n)], pa.binary()),
        "d": pa.array([epoch + datetime.timedelta(days=rng.randint(-100000, 100000)) for i in range(n)], pa.date32()),
        "t_ms": pa.array([rng.randint(0, 86400 * 1000 - 1) for i in range(n)], pa.int32()).cast(pa.time32("ms")),
        "t_us": pa.array([rng.randint(0, 86400 * 10**6 - 1) for i in range(n)], pa.int64()).cast(pa.time64("us")),
        "t_ns": pa.array([rng.randint(0, 86400 * 10**9 - 1) for i in range(n)], pa.int64()).cast(pa.time64("ns")),
        "ts_ms": pa.array([rng.randint(-(2**40), 2**40) for i in range(n)], pa.int64()).cast(pa.timestamp("ms")),
        "ts_us": pa.array([rng.randint(-(2**50), 2**50) for i in range(n)], pa.int64()).cast(
            pa.timestamp("us", tz="UTC")
        ),
        "ts_ns": pa.array([rng.randint(-(2**62), 2**62) for i in range(n)], pa.int64()).cast(pa.timestamp("ns")),
        "dec": pa.array(
            [decimal.Decimal(rng.randint(-(10**19) + 1, 10**19 - 1)).scaleb(-4) for i in range(n)], pa.decimal128(20, 4)
        ),
        "dec9": pa.array(
            [decimal.Decimal(rng.randint(-(10**8), 10**8)).scaleb(-2) for i in range(n)], pa.decimal128(9, 2)
        ),
        "uid": pa.array([rng.randbytes(16) for i in range(n)], pa.uuid()),
        "nul": pa.nulls(n),
    }
    return pa.table(columns)


def fnv(data):
    value = 0xCBF29CE484222325
    for byte in data:
        value = ((value ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return value


def limbs(magnitude):
    out = []
    while magnitude:
        out.append(str(magnitude % 10**9))
        magnitude //= 10**9
    return ",".join(out)


def float_bits(value):
    return f"f{struct.unpack('<Q', struct.pack('<d', float(value)))[0]:016x}"


def render(value, arrow_type, raw, adjusted):
    """One cell as the C test renders it."""
    if value is None:
        return "-"
    if pa.types.is_boolean(arrow_type):
        return "t" if value else "f"
    if pa.types.is_uint64(arrow_type) and value >= 2**63:
        return "D+0:" + limbs(value)
    if pa.types.is_integer(arrow_type):
        return str(value)
    if pa.types.is_floating(arrow_type):
        return float_bits(value)
    if pa.types.is_string(arrow_type) or pa.types.is_binary(arrow_type):
        data = value.encode() if isinstance(value, str) else value
        if len(data) > INLINE_MAX:
            return f"x{len(data)}:{fnv(data):016x}"
        return ("s" + value) if isinstance(value, str) else "b" + data.hex()
    if pa.types.is_date32(arrow_type):
        return f"d{raw}"
    if pa.types.is_time(arrow_type):
        nanos = raw * {"ms": 10**6, "us": 10**3, "ns": 1}[arrow_type.unit]
        return ("T%d" if adjusted else "t%d") % nanos
    if pa.types.is_timestamp(arrow_type):
        per = {"ms": 10**3, "us": 10**6, "ns": 10**9}[arrow_type.unit]
        seconds, rest = divmod(raw, per)
        return f"{'Z' if adjusted else 'L'}{seconds}.{rest * (10**9 // per)}"
    if pa.types.is_decimal(arrow_type):
        unscaled = int(value.scaleb(arrow_type.scale))
        return f"D{'-' if unscaled < 0 else '+'}{arrow_type.scale}:{limbs(abs(unscaled))}"
    if isinstance(arrow_type, pa.UuidType):
        # pyarrow writes the extension as 16 plain bytes, with no UUID logical type in the file
        return "b" + value.bytes.hex()
    raise SystemExit(f"no rendering for {arrow_type}")


def pq_expect(path):
    """Every row of the file as read by pyarrow, cells joined by |."""
    table = pq.read_table(path)
    schema = pq.ParquetFile(path).schema
    columns = []
    for index, field in enumerate(table.schema):
        adjusted = '"isAdjustedToUTC": true' in schema.column(index).logical_type.to_json()
        column = table.column(index)
        values = column.to_pylist()
        raw = values
        if pa.types.is_temporal(field.type):
            raw = column.cast(pa.int32() if field.type.bit_width == INT32_BITS else pa.int64()).to_pylist()
        columns.append([render(v, field.type, raw[i], adjusted) for i, v in enumerate(values)])
    return "".join("|".join(column[row] for column in columns) + "\n" for row in range(table.num_rows)).encode()


def varint(value):
    out = bytearray()
    while value >> 7:
        out.append(value & 0x7F | 0x80)
        value >>= 7
    out.append(value)
    return bytes(out)


def thrift(fields):
    """A Thrift compact struct from (id, kind, value), kind one of bool, i32, i64, str, list_i32, list_str,
    list_struct, struct; ids rising."""
    out = bytearray()
    last = 0
    for field_id, kind, value in fields:
        codes = {"i32": 5, "i64": 6, "str": 8, "list_i32": 9, "list_str": 9, "list_struct": 9, "struct": 12}
        code = (1 if value else 2) if kind == "bool" else codes[kind]
        delta = field_id - last
        if 0 < delta < 16:
            out.append(delta << 4 | code)
        else:
            out.append(code)
            out += varint(field_id << 1)
        last = field_id
        if kind in ("i32", "i64"):
            out += varint(value << 1 if value >= 0 else (-value << 1) - 1)
        elif kind == "str":
            out += varint(len(value)) + value
        elif kind == "struct":
            out += value
        elif kind != "bool":
            element = {"list_i32": 5, "list_str": 8, "list_struct": 12}[kind]
            if len(value) < 15:
                out.append(len(value) << 4 | element)
            else:
                out += bytes([0xF0 | element]) + varint(len(value))
            for item in value:
                if kind == "list_i32":
                    out += varint(item << 1)
                elif kind == "list_str":
                    out += varint(len(item)) + item
                else:
                    out += item
    out.append(0)
    return bytes(out)


TIME_WRAPS = 18446744073709552  # times 1,000 wraps past 2^64 to 384
LZ4_VALUES = [513, 2048, 3, 4, 5, 6, 7, 8, 9, 10]


def lz4_files():
    """Two files of one LZ4 page (codec 5): raw LZ4 whose first 8 bytes also read as a Hadoop frame header of 8
    stored bytes, and the same block in a real Hadoop frame."""
    plain_page = struct.pack(f"<{len(LZ4_VALUES)}i", *LZ4_VALUES)
    raw = bytes([0xF0, len(plain_page) - 15]) + plain_page  # literals only
    if struct.unpack(">I", raw[4:8])[0] != len(raw[8:16]):
        raise SystemExit("the LZ4 page does not look like a Hadoop frame")
    int32 = [(1, "i32", 1), (3, "i32", 0), (4, "str", b"v")]
    one_page_file("pq_lz4_ambiguous.parquet", int32, len(LZ4_VALUES), plain_page, (5, raw))
    hadoop = struct.pack(">II", len(plain_page), len(raw)) + raw
    one_page_file("pq_lz4_hadoop.parquet", int32, len(LZ4_VALUES), plain_page, (5, hadoop))
    for name in ("pq_lz4_ambiguous.parquet", "pq_lz4_hadoop.parquet"):
        if pq.read_table(DATA / name).column(0).to_pylist() != LZ4_VALUES:
            raise SystemExit(f"{name} reads back differently")


def uuid_file():
    """pyarrow writes no UUID logical type: one FIXED_LEN_BYTE_ARRAY(16) column that has it, two values."""
    plain_page = bytes(range(16)) + bytes(range(255, 239, -1))
    uuid = [
        (1, "i32", 7),
        (2, "i32", 16),
        (3, "i32", 0),
        (4, "str", b"v"),
        (10, "struct", thrift([(14, "struct", thrift([]))])),
    ]
    one_page_file("pq_uuid.parquet", uuid, 2, plain_page, (0, plain_page))
    if [v.hex() for v in pq.read_table(DATA / "pq_uuid.parquet").column(0).to_pylist()] != [
        plain_page[:16].hex(),
        plain_page[16:].hex(),
    ]:
        raise SystemExit("pq_uuid.parquet reads back differently")


JULIAN_EPOCH = 2440588  # the Julian day of 1970-01-01
DAY_NANOS = 86400 * 10**9
WKB_POINTS = [struct.pack("<BIdd", 1, 1, 1.0, 2.0), struct.pack("<BIdd", 1, 1, -3.5, 0.25)]


def byte_array_page(values):
    return b"".join(struct.pack("<I", len(value)) + value for value in values)


def edge_files():
    """Columns other writers make: GEOMETRY and a logical type newer than the reader (union id 40) over WKB bytes;
    INT96 timestamps far in the past with nanoseconds, and one whose time is outside the day; TIMESTAMP(MILLIS) at
    the ends of int64. Each with the cells the C test renders."""
    wkb = byte_array_page(WKB_POINTS)
    want = "".join(f"b{value.hex()}\n" for value in WKB_POINTS).encode()
    for name, union_id in (("pq_geometry", 17), ("pq_logical_new", 40)):
        leaf = [
            (1, "i32", 6),
            (3, "i32", 0),
            (4, "str", b"v"),
            (10, "struct", thrift([(union_id, "struct", thrift([]))])),
        ]
        one_page_file(f"{name}.parquet", leaf, len(WKB_POINTS), wkb, (0, wkb))
        (DATA / f"{name}.expect").write_bytes(want)
    if pq.read_table(DATA / "pq_geometry.parquet").column(0).to_pylist() != WKB_POINTS:
        raise SystemExit("pq_geometry.parquet reads back differently")
    epoch = datetime.date(1970, 1, 1)
    days = [(datetime.date(1500, 1, 1) - epoch).days, 0, (datetime.date(2262, 4, 11) - epoch).days]
    nanos = [1, 0, 0]
    int96 = b"".join(struct.pack("<qi", n, JULIAN_EPOCH + d) for n, d in zip(nanos, days, strict=True))
    leaf = [(1, "i32", 3), (3, "i32", 0), (4, "str", b"v")]
    one_page_file("pq_int96.parquet", leaf, len(days), int96, (0, int96))
    (DATA / "pq_int96.expect").write_bytes(
        "".join(f"L{d * 86400 + n // 10**9}.{n % 10**9}\n" for n, d in zip(nanos, days, strict=True)).encode()
    )
    back = pq.read_table(DATA / "pq_int96.parquet", coerce_int96_timestamp_unit="us").column(0).to_pylist()
    if [value.date() for value in back] != [epoch + datetime.timedelta(days=d) for d in days]:
        raise SystemExit("pq_int96.parquet reads back differently")
    bad = struct.pack("<qi", DAY_NANOS, JULIAN_EPOCH)
    one_page_file("pq_int96_bad.parquet", leaf, 1, bad, (0, bad))
    millis = [2**63 - 1, -(2**63)]
    page = struct.pack("<2q", *millis)
    unit = thrift([(1, "struct", thrift([]))])
    timestamp = thrift([(1, "bool", False), (2, "struct", unit)])
    leaf = [(1, "i32", 2), (3, "i32", 0), (4, "str", b"v"), (10, "struct", thrift([(8, "struct", timestamp)]))]
    one_page_file("pq_ts_edge.parquet", leaf, len(millis), page, (0, page))
    if pq.read_table(DATA / "pq_ts_edge.parquet").column(0).cast(pa.int64()).to_pylist() != millis:
        raise SystemExit("pq_ts_edge.parquet reads back differently")
    (DATA / "pq_ts_edge.expect").write_bytes("".join(f"L{m // 1000}.{m % 1000 * 10**6}\n" for m in millis).encode())


def one_page_file(name, leaf, count, plain_page, page, *, repeat=False):
    """A file of one required column (leaf: its SchemaElement fields) in one PLAIN data page v1; page: (codec, body);
    repeat: the footer lists its schema a second time, after the row groups."""
    codec, body = page
    physical = leaf[0][2]
    header = thrift(
        [
            (1, "i32", 0),
            (2, "i32", len(plain_page)),
            (3, "i32", len(body)),
            (5, "struct", thrift([(1, "i32", count), (2, "i32", 0), (3, "i32", 3), (4, "i32", 3)])),
        ]
    )
    page_offset = 4
    column = thrift(
        [
            (1, "i32", physical),
            (2, "list_i32", [0]),
            (3, "list_str", [b"v"]),
            (4, "i32", codec),
            (5, "i64", count),
            (6, "i64", len(header) + len(plain_page)),
            (7, "i64", len(header) + len(body)),
            (9, "i64", page_offset),
        ]
    )
    chunk = thrift([(2, "i64", page_offset), (3, "struct", column)])
    group = thrift([(1, "list_struct", [chunk]), (2, "i64", len(header) + len(plain_page)), (3, "i64", count)])
    schema = [thrift([(4, "str", b"schema"), (5, "i32", 1)]), thrift(leaf)]
    fields = [(1, "i32", 1), (2, "list_struct", schema), (3, "i64", count), (4, "list_struct", [group])]
    footer = thrift(fields + ([(2, "list_struct", schema)] if repeat else []))
    (DATA / name).write_bytes(b"PAR1" + header + body + footer + struct.pack("<I", len(footer)) + b"PAR1")


WIDE_ROWS = 10


def wide_flat_file(name, cols, flags):
    """A flat file of cols columns and 10 rows, with the values wide_check.h expects (booleans when flags)."""
    columns = {}
    for c in range(cols):
        if c == 699:
            values = pa.array([f"q,{r}" for r in range(WIDE_ROWS)], pa.string())
        elif flags:
            values = pa.array(
                [None if (r == 7 and c == 599) else (r + c) % 3 == 0 for r in range(WIDE_ROWS)], pa.bool_()
            )
        else:
            values = pa.array([None if (r == 7 and c == 599) else r * 10000 + c for r in range(WIDE_ROWS)], pa.int32())
        columns[f"c{c + 1}"] = values
    table = pa.table(columns)
    pq.write_table(table, DATA / name, use_dictionary=False, write_statistics=False)
    back = pq.read_table(DATA / name)
    for c in range(cols):
        if back.column(c).to_pylist() != table.column(c).to_pylist():
            raise SystemExit(f"{name} column {c + 1} reads back differently")


def broken_footer_files():
    """A footer that repeats its schema, and a TIME(MICROS) value that wraps when scaled to nanoseconds."""
    int64 = [(1, "i32", 2), (3, "i32", 0), (4, "str", b"v")]
    plain_page = struct.pack("<q", 1)
    one_page_file("pq_two_schemas.parquet", int64, 1, plain_page, (0, plain_page), repeat=True)
    bad_decimal = [*int64, (6, "i32", 5), (7, "i32", 40), (8, "i32", 10)]
    one_page_file("pq_decimal_scale.parquet", bad_decimal, 1, plain_page, (0, plain_page))
    plain_page = struct.pack("<q", TIME_WRAPS)
    one_page_file("pq_time_wrap.parquet", [*int64, (6, "i32", 8)], 1, plain_page, (0, plain_page))


def parquet_seeds():
    """Files under the fuzzer's 4,200 bytes for z_io_reader_parquet: a few columns each, through each codec, page
    version and encoding."""
    seeds = DATA.parent / "fuzz" / "seeds" / "reader_parquet"
    seeds.mkdir(parents=True, exist_ok=True)
    table = pq_table().slice(2, 12)  # past the long string of row 1
    common = {"row_group_size": 6, "data_page_size": 64, "store_decimal_as_integer": True, "store_schema": False}
    variants = {
        "plain_v1": (["i32", "b", "s", "nul"], {"compression": "none", "use_dictionary": False}),
        "crc_v1": (["f16", "d", "uid"], {"compression": "none", "write_page_checksum": True}),
        "dict_snappy": (["s", "u8", "t_ms"], {"compression": "snappy"}),
        "zstd_v2": (["i64", "ts_us", "dec9"], {"compression": "zstd", "data_page_version": "2.0"}),
        "gzip_v2": (["u64", "dec", "t_ns"], {"compression": "gzip", "data_page_version": "2.0"}),
        "lz4": (["f32", "ts_ms"], {"compression": "lz4"}),
        "delta": (
            ["i32", "bin", "f64"],
            {
                "compression": "none",
                "use_dictionary": False,
                "column_encoding": {
                    "i32": "DELTA_BINARY_PACKED",
                    "bin": "DELTA_BYTE_ARRAY",
                    "f64": "BYTE_STREAM_SPLIT",
                },
            },
        ),
        "delta_length": (
            ["s"],
            {"compression": "none", "use_dictionary": False, "column_encoding": {"s": "DELTA_LENGTH_BYTE_ARRAY"}},
        ),
    }
    for name, (columns, options) in variants.items():
        pq.write_table(table.select(columns), seeds / name, **common, **options)
        if (seeds / name).stat().st_size > FUZZ_MAX_LEN:
            raise SystemExit(f"seed {name} is above the fuzzer's length")
    for name in ("pq_lz4_ambiguous.parquet", "pq_lz4_hadoop.parquet"):
        (seeds / name.removesuffix(".parquet")).write_bytes((DATA / name).read_bytes())


def parquet_files():
    table = pq_table()
    common = {"row_group_size": 1000, "data_page_size": 4096, "store_decimal_as_integer": True}
    files = {
        "pq_none.parquet": {"compression": "none", "data_page_version": "1.0", "write_page_checksum": True},
        "pq_snappy.parquet": {"compression": "snappy", "data_page_version": "1.0"},
        "pq_gzip.parquet": {"compression": "gzip", "data_page_version": "2.0"},
        "pq_zstd.parquet": {"compression": "zstd", "data_page_version": "2.0", "write_page_checksum": True},
        "pq_lz4.parquet": {"compression": "lz4", "data_page_version": "1.0"},
        "pq_enc1.parquet": {
            "compression": "none",
            "data_page_version": "1.0",
            "use_dictionary": False,
            "column_encoding": {
                "i32": "DELTA_BINARY_PACKED",
                "i64": "DELTA_BINARY_PACKED",
                "s": "DELTA_BYTE_ARRAY",
                "bin": "DELTA_LENGTH_BYTE_ARRAY",
                "f32": "BYTE_STREAM_SPLIT",
                "f64": "BYTE_STREAM_SPLIT",
                "u32": "BYTE_STREAM_SPLIT",
                "dec": "BYTE_STREAM_SPLIT",
                "uid": "DELTA_BYTE_ARRAY",
                "dec9": "DELTA_BINARY_PACKED",
            },
        },
        "pq_enc2.parquet": {
            "compression": "snappy",
            "data_page_version": "2.0",
            "use_dictionary": False,
            "column_encoding": {
                "i32": "DELTA_BINARY_PACKED",
                "i64": "BYTE_STREAM_SPLIT",
                "s": "DELTA_LENGTH_BYTE_ARRAY",
                "bin": "DELTA_BYTE_ARRAY",
                "f64": "BYTE_STREAM_SPLIT",
                "u64": "DELTA_BINARY_PACKED",
                "ts_ns": "DELTA_BINARY_PACKED",
                "dec": "DELTA_BYTE_ARRAY",
            },
        },
    }
    expect = None
    for name, options in files.items():
        pq.write_table(table, DATA / name, **common, **options)
        rendered = pq_expect(DATA / name)
        if expect is not None and rendered != expect:
            raise SystemExit(f"{name} reads back differently")
        expect = rendered
    (DATA / "pq.expect").write_bytes(expect)
    # Refused by name: a codec that is left out, and column data in another file.
    small = pa.table({"k": pa.array([1, 2, 3], pa.int64())})
    pq.write_table(small, DATA / "pq_brotli.parquet", compression="brotli")
    pq.write_table(small, DATA / "pq_small.parquet")
    meta = pq.ParquetFile(DATA / "pq_small.parquet").metadata
    meta.set_file_path("elsewhere.parquet")
    pq.write_metadata(small.schema, DATA / "pq_file_path.parquet", metadata_collector=[meta])
    (DATA / "pq_small.parquet").unlink()


def dict_shuffled_file():
    """20,000 distinct int64 values, then the same values shuffled, in one dictionary-encoded column chunk: the second
    half looks the dictionary up out of order, across its temp extents."""
    rng = random.Random(11)
    values = [i * 7919 for i in range(20000)]
    shuffled = values[:]
    rng.shuffle(shuffled)
    table = pa.table({"v": pa.array(values + shuffled, pa.int64())})
    pq.write_table(
        table,
        DATA / "pq_dict_shuffled.parquet",
        use_dictionary=True,
        compression="zstd",
        row_group_size=40000,
        dictionary_pagesize_limit=1 << 20,
    )


def main():
    DATA.mkdir(exist_ok=True)
    dict_shuffled_file()
    parquet_files()
    wide_flat_file("pq_flat_2.parquet", 2, False)
    wide_flat_file("pq_flat_wide.parquet", 2000, False)
    wide_flat_file("pq_flat_10k.parquet", 10000, True)
    lz4_files()
    uuid_file()
    broken_footer_files()
    edge_files()
    parquet_seeds()
    gen_variant.write(DATA, thrift, pq, DATA.parent / "fuzz" / "seeds" / "reader_parquet")
    gen_nested.write(DATA, thrift, pq, DATA.parent / "fuzz" / "seeds" / "reader_parquet")
    rows, expect = csv_rows(9000)
    (DATA / "rows.csv").write_bytes(rows)
    (DATA / "rows.expect").write_bytes(expect)
    (DATA / "rows.csv.gz").write_bytes(gzip.compress(rows, mtime=0))
    (DATA / "rows.csv.zst").write_bytes(zstandard.ZstdCompressor(level=3, write_checksum=True).compress(rows))
    for size in (1, 1000, 300000):
        data = plain(size, size)
        name = f"p{size}"
        (DATA / f"{name}.bin").write_bytes(data)
        (DATA / f"{name}.snappy").write_bytes(compress("snappy", data))
        (DATA / f"{name}.lz4raw").write_bytes(compress("lz4_raw", data))
        (DATA / f"{name}.lz4frame").write_bytes(compress("lz4", data))
        (DATA / f"{name}.lz4hadoop").write_bytes(hadoop(data))
        half = len(data) // 2
        (DATA / f"{name}.gz").write_bytes(gzip.compress(data[:half], mtime=0) + gzip.compress(data[half:], mtime=0))
        # What the gzip writer must give byte for byte: zlib level 6, 14 window bits, memory level 7.
        deflater = zlib.compressobj(6, zlib.DEFLATED, 16 + 14, 7)
        written = deflater.compress(data) + deflater.flush()
        if gzip.decompress(written) != data:
            raise SystemExit(f"{name}.gzw does not read back")
        (DATA / f"{name}.gzw").write_bytes(written)
        far = zstandard.ZstdCompressor(level=19, write_checksum=True, write_content_size=True)
        fast = zstandard.ZstdCompressor(level=1, write_checksum=False, write_content_size=False)
        skippable = struct.pack("<II", 0x184D2A5E, 5) + b"skip!"
        (DATA / f"{name}.zst").write_bytes(far.compress(data[:half]) + skippable + fast.compress(data[half:]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
