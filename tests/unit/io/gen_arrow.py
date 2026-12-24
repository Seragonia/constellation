"""Writes the Arrow IPC files the arrow_ipc tests read, and the rows each one must read back as.

Run as `py -3.11 -P tests/unit/io/gen_arrow.py` from the repository root. pyarrow is a check tool only: the engine never
loads it. Every cell has one canonical text, the same one the C test prints:
  NULL, true/false, integers in decimal, floats as the 16 hex digits of their IEEE bits, strings and binary as x plus
  lower-case hex, decimals and dates as their text, a list as [a,b], a struct or map as {key=value,...} with keys in
  name or UTF-8 order, each key as x plus hex.
"""

import datetime
import decimal
import os
import random
import struct

import flatbuffers
import numpy as np
import pyarrow as pa

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
ROWS_PER_BATCH = (5, 2, 10)


def hexs(b):
    return "x" + b.hex()


def canon_float(v):
    return "%016x" % struct.unpack("<Q", struct.pack("<d", float(v)))[0]


def canon_struct(fields):
    return "{" + ",".join(f"{hexs(k.encode())}={v}" for k, v in fields) + "}"


def make_columns(rng):
    n = sum(ROWS_PER_BATCH)
    cols = []

    def col(name, typ, values, canon):
        cols.append((name, typ, values, canon))

    def maybe(p, make):
        return None if rng.random() < p else make()

    flags = [maybe(0.25, lambda: rng.random() < 0.5) for _ in range(n)]
    col("flag", pa.bool_(), flags, lambda v: "NULL" if v is None else ("true" if v else "false"))

    i8 = [maybe(0.25, lambda: rng.randint(-128, 127)) for _ in range(n)]
    col("i8", pa.int8(), i8, lambda v: "NULL" if v is None else str(v))

    u64 = [maybe(0.25, lambda: rng.randint(0, 2**63 - 1)) for _ in range(n)]
    col("u64", pa.uint64(), u64, lambda v: "NULL" if v is None else str(v))

    i64 = [maybe(0.25, lambda: rng.randint(-(2**62), 2**62)) for _ in range(n)]
    col("i64", pa.int64(), i64, lambda v: "NULL" if v is None else str(v))

    f16 = [maybe(0.25, lambda: rng.choice([1.5, -0.25, 65504.0, 0.0, 2.0])) for _ in range(n)]
    col("f16", pa.float16(), f16, lambda v: "NULL" if v is None else canon_float(v))

    f32 = [maybe(0.25, lambda: rng.choice([0.5, -3.25, 1e30, 0.125])) for _ in range(n)]
    col(
        "f32",
        pa.float32(),
        f32,
        lambda v: "NULL" if v is None else canon_float(struct.unpack("<f", struct.pack("<f", v))[0]),
    )

    f64 = [maybe(0.25, lambda: rng.uniform(-1e6, 1e6)) for _ in range(n)]
    col("f64", pa.float64(), f64, lambda v: "NULL" if v is None else canon_float(v))

    dec = [maybe(0.25, lambda: decimal.Decimal(rng.randint(-99999999, 99999999)).scaleb(-2)) for _ in range(n)]
    col("dec", pa.decimal128(10, 2), dec, lambda v: "NULL" if v is None else str(v))

    txt = [maybe(0.25, lambda: rng.choice(["", "a", "héllo", "tab\tand|pipe", "x" * 40])) for _ in range(n)]
    col("txt", pa.utf8(), txt, lambda v: "NULL" if v is None else hexs(v.encode()))

    bin_ = [maybe(0.25, lambda: bytes(rng.randrange(256) for _ in range(rng.randint(0, 8)))) for _ in range(n)]
    col("bin", pa.binary(), bin_, lambda v: "NULL" if v is None else hexs(v))

    fsb = [maybe(0.25, lambda: bytes(rng.randrange(256) for _ in range(4))) for _ in range(n)]
    col("fsb", pa.binary(4), fsb, lambda v: "NULL" if v is None else hexs(v))

    day = [
        maybe(0.25, lambda: datetime.date(1970, 1, 1) + datetime.timedelta(days=rng.randint(-20000, 40000)))
        for _ in range(n)
    ]
    col("day", pa.date32(), day, lambda v: "NULL" if v is None else v.isoformat())

    struct_t = pa.struct([("b", pa.utf8()), ("a", pa.int32())])

    def make_item():
        return maybe(
            0.2,
            lambda: {"a": maybe(0.2, lambda: rng.randint(-5, 5)), "b": maybe(0.2, lambda: rng.choice(["p", "q", ""]))},
        )

    lst = [maybe(0.2, lambda: [make_item() for _ in range(rng.randint(0, 3))]) for _ in range(n)]

    def canon_item(d):
        if d is None:
            return "NULL"
        return canon_struct(
            [
                ("a", "NULL" if d["a"] is None else str(d["a"])),
                ("b", "NULL" if d["b"] is None else hexs(d["b"].encode())),
            ]
        )

    def canon_list(v):
        if v is None:
            return "NULL"
        return "[" + ",".join(canon_item(d) for d in v) + "]"

    col("lst", pa.list_(struct_t), lst, canon_list)

    def make_map():
        keys = rng.sample(["k1", "k2", "k3", "é", "a"], rng.randint(0, 3))
        return [(k, rng.randint(-9, 9)) for k in keys]

    mp = [maybe(0.2, make_map) for _ in range(n)]

    def canon_map(v):
        if v is None:
            return "NULL"
        items = sorted(v, key=lambda kv: kv[0].encode())
        return "{" + ",".join(f"{hexs(k.encode())}={val}" for k, val in items) + "}"

    col("map", pa.map_(pa.utf8(), pa.int32()), mp, canon_map)

    dct_values = ["red", "green", "blue"]
    dct = [maybe(0.25, lambda: rng.randrange(3)) for _ in range(n)]
    col(
        "dict",
        pa.dictionary(pa.int8(), pa.utf8()),
        dct,
        lambda v: "NULL" if v is None else hexs(dct_values[v].encode()),
    )

    ree = []
    while len(ree) < n:
        value = rng.choice(["u", "v", None])
        ree += [value] * rng.randint(1, 4)
    ree = ree[:n]
    col("ree", pa.run_end_encoded(pa.int32(), pa.utf8()), ree, lambda v: "NULL" if v is None else hexs(v.encode()))

    uni = []
    for _ in range(n):
        if rng.random() < 0.5:
            uni.append((0, maybe(0.25, lambda: rng.randint(-1000, 1000))))
        else:
            uni.append((1, maybe(0.25, lambda: rng.choice(["one", "two"]))))
    col(
        "uni",
        pa.dense_union([pa.field("i", pa.int32()), pa.field("s", pa.utf8())]),
        uni,
        lambda v: "NULL" if v[1] is None else (str(v[1]) if v[0] == 0 else hexs(v[1].encode())),
    )

    long_text = [maybe(0.25, lambda: ("L%05d" % rng.randint(0, 99999)) * rng.choice([1, 300])) for _ in range(n)]
    col("long", pa.utf8(), long_text, lambda v: "NULL" if v is None else hexs(v.encode()))
    return cols


def build_arrays(cols):
    arrays = []
    for _, typ, values, _ in cols:
        if typ == pa.utf8() or typ == pa.binary() or typ == pa.binary(4) or typ == pa.bool_():
            arrays.append(pa.array(values, type=typ))
        elif pa.types.is_decimal(typ):
            arrays.append(pa.array(values, type=typ))
        elif pa.types.is_date(typ):
            arrays.append(pa.array(values, type=typ))
        elif pa.types.is_dictionary(typ):
            idx = pa.array(values, type=typ.index_type)
            arrays.append(pa.DictionaryArray.from_arrays(idx, pa.array(["red", "green", "blue"])))
        elif pa.types.is_run_end_encoded(typ):
            runs, ends = [], []
            for i, v in enumerate(values):
                if runs and runs[-1] == v:
                    ends[-1] = i + 1
                else:
                    runs.append(v)
                    ends.append(i + 1)
            arrays.append(pa.RunEndEncodedArray.from_arrays(pa.array(ends, pa.int32()), pa.array(runs, pa.utf8())))
        elif pa.types.is_union(typ):
            codes = [c for c, _ in values]
            offsets, ints, strs = [], [], []
            for c, v in values:
                if c == 0:
                    offsets.append(len(ints))
                    ints.append(v)
                else:
                    offsets.append(len(strs))
                    strs.append(v)
            arrays.append(
                pa.UnionArray.from_dense(
                    pa.array(codes, pa.int8()),
                    pa.array(offsets, pa.int32()),
                    [pa.array(ints, pa.int32()), pa.array(strs, pa.utf8())],
                    ["i", "s"],
                    [0, 1],
                )
            )
        elif pa.types.is_map(typ):
            arrays.append(pa.array([None if v is None else list(v) for v in values], type=typ))
        elif pa.types.is_list(typ):
            rows = [
                None if v is None else [None if d is None else {"a": d["a"], "b": d["b"]} for d in v] for v in values
            ]
            arrays.append(pa.array(rows, type=typ))
        elif typ == pa.float16():
            arrays.append(pa.array([None if v is None else np.float16(v) for v in values], type=pa.float16()))
        else:
            arrays.append(pa.array(values, type=typ))
    return arrays


def write_types(name, arrays, cols, options, file_form):
    schema = pa.schema([pa.field(c[0], a.type, nullable=True) for c, a in zip(cols, arrays, strict=False)])
    path = os.path.join(DATA, name)
    cuts = [0]
    for size in ROWS_PER_BATCH:
        cuts.append(cuts[-1] + size)
    with pa.OSFile(path, "wb") as sink:
        writer = (
            pa.ipc.new_file(sink, schema, options=options)
            if file_form
            else pa.ipc.new_stream(sink, schema, options=options)
        )
        for lo, hi in zip(cuts, cuts[1:], strict=False):
            batch = pa.RecordBatch.from_arrays([a.slice(lo, hi - lo) for a in arrays], schema=schema)
            writer.write_batch(batch)
        writer.close()


def write_rows(name, cols):
    cuts = [0]
    for size in ROWS_PER_BATCH:
        cuts.append(cuts[-1] + size)
    lines = []
    n = cuts[-1]
    for i in range(n):
        lines.append("|".join(c[3](c[2][i]) for c in cols))
    with open(os.path.join(DATA, name), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")


def u32(b, p):
    return struct.unpack_from("<I", b, p)[0]


def i32(b, p):
    return struct.unpack_from("<i", b, p)[0]


def i64(b, p):
    return struct.unpack_from("<q", b, p)[0]


def field_at(b, table, idx):
    """The position of a table's field idx, or None when it is absent."""
    vtable = table - i32(b, table)
    if 4 + 2 * idx >= struct.unpack_from("<H", b, vtable)[0]:
        return None
    off = struct.unpack_from("<H", b, vtable + 4 + 2 * idx)[0]
    return None if off == 0 else table + off


def deref(b, p):
    return p + u32(b, p)


def good_table():
    a = pa.array(list(range(1, 9)), pa.int32())
    t = ["x", "yy", "zzz", "w", "v", "uu", "t", "ss"]
    return pa.table({"a": a, "b": pa.array(t, pa.utf8())})


def messages(b):
    """Each message's start, its flatbuffer root, its metadata length and its body length, from the stream start."""
    out = []
    pos = 0
    while pos + 8 <= len(b):
        ln = i32(b, pos + 4)
        if ln == 0:
            break
        root = deref(b, pos + 8)
        body = i64(b, field_at(b, root, 3)) if field_at(b, root, 3) else 0
        out.append((pos, root, ln, body))
        pos += 8 + ln + body
    return out


def write_corrupt(name, data):
    with open(os.path.join(DATA, name), "wb") as f:
        f.write(data)


def write_errors():
    table = good_table()
    stream_path = os.path.join(DATA, "arrow_good_stream.arrow")
    file_path = os.path.join(DATA, "arrow_good_file.arrow")
    zstd_path = os.path.join(DATA, "arrow_good_zstd.arrow")
    with pa.OSFile(stream_path, "wb") as sink:
        w = pa.ipc.new_stream(sink, table.schema)
        for batch in table.to_batches(max_chunksize=4):
            w.write_batch(batch)
        w.close()
    with pa.OSFile(file_path, "wb") as sink:
        w = pa.ipc.new_file(sink, table.schema)
        for batch in table.to_batches(max_chunksize=4):
            w.write_batch(batch)
        w.close()
    with pa.OSFile(zstd_path, "wb") as sink:
        w = pa.ipc.new_stream(sink, table.schema, options=pa.ipc.IpcWriteOptions(compression="zstd"))
        for batch in table.to_batches(max_chunksize=4):
            w.write_batch(batch)
        w.close()
    good = open(stream_path, "rb").read()
    gfile = open(file_path, "rb").read()
    msgs = messages(good)
    assert len(msgs) == 3, len(msgs)  # schema, two batches
    schema_pos, _, schema_len, _ = msgs[0]
    batch1 = msgs[1]
    batch2 = msgs[2]
    eos = len(good) - 8

    corrupt = []
    # Cut short: no end marker, or a message or a length that is not all there.
    for cut in [
        0,
        3,
        6,
        9,
        schema_pos + 12,
        schema_pos + 8 + schema_len,
        batch1[0] + 20,
        batch1[0] + 8 + batch1[2] + 2,
        batch2[0] + 12,
        eos,
        eos + 4,
    ]:
        corrupt.append(good[:cut])
    # Framing: a bad continuation, a length past the source, a negative length, and a root offset past the message.
    corrupt.append(b"\x12\x34\x56\x78" + good[4:])
    corrupt.append(good[:4] + struct.pack("<i", 0x7FFFFF0) + good[8:])
    corrupt.append(good[:4] + struct.pack("<i", -8) + good[8:])
    corrupt.append(good[:8] + struct.pack("<I", 0x7FFFFFFF) + good[12:])
    # A message whose body is past the source or negative, and a record batch whose lengths are wrong.
    root1 = batch1[1]
    body_field = field_at(good, root1, 3)
    corrupt.append(good[:body_field] + struct.pack("<q", 1 << 40) + good[body_field + 8 :])
    corrupt.append(good[:body_field] + struct.pack("<q", -1000) + good[body_field + 8 :])
    header = deref(good, field_at(good, root1, 2))
    nodes = deref(good, field_at(good, header, 1))
    buffers = deref(good, field_at(good, header, 2))
    n0 = nodes + 4
    corrupt.append(good[:n0] + struct.pack("<q", -5) + good[n0 + 8 :])
    corrupt.append(good[: n0 + 8] + struct.pack("<q", 1000) + good[n0 + 16 :])
    b1 = buffers + 4 + 16 * 1
    corrupt.append(good[:b1] + struct.pack("<q", 1 << 40) + good[b1 + 8 :])
    corrupt.append(good[: b1 + 8] + struct.pack("<q", 1 << 40) + good[b1 + 16 :])
    # Missing schema: stream starts with record batch.
    corrupt.append(good[batch1[0] :])
    # The file form: a bad magic, footer length or trailing magic, and a file cut one byte short.
    corrupt.append(b"ARROW2" + gfile[6:])
    footer_len_at = len(gfile) - 10
    corrupt.append(gfile[:footer_len_at] + struct.pack("<i", 1 << 30) + gfile[footer_len_at + 4 :])
    corrupt.append(gfile[:-6] + b"ARROW2")
    corrupt.append(gfile[:-1])
    corrupt.append(gfile[:8] + struct.pack("<I", 0x7FFFFFFF) + gfile[12:])
    for i, data in enumerate(corrupt):
        write_corrupt("arrow_corrupt_%02d.arrow" % i, data)
    assert len(corrupt) >= 15, len(corrupt)

    # A big-endian schema: a Schema table whose endianness is big, with no fields. The reader refuses it.
    write_corrupt("arrow_bigendian.arrow", big_endian_stream())
    write_bad_footer_and_map(gfile)

    # An unknown body codec: the codec of the ZSTD file (1, present in the table) is set to a value that no codec reads.
    zs = bytearray(open(zstd_path, "rb").read())
    zroot = messages(bytes(zs))[1][1]
    zheader = deref(bytes(zs), field_at(bytes(zs), zroot, 2))
    zcomp = deref(bytes(zs), field_at(bytes(zs), zheader, 3))
    zs[field_at(bytes(zs), zcomp, 0)] = 5
    write_corrupt("arrow_unknown_codec.arrow", bytes(zs))
    return len(corrupt)


def write_bad_footer_and_map(gfile):
    b = bytearray(gfile)
    footer = len(b) - 10 - i32(b, len(b) - 10)
    schema = deref(b, field_at(b, deref(b, footer), 1))
    vt = schema - i32(b, schema)
    assert struct.unpack_from("<4H", b, vt) == (8, 8, 0, 4)
    struct.pack_into("<4H", b, vt, 8, 16, 4, 12)
    b[schema + 4 : schema + 4] = struct.pack("<h6x", 1)
    struct.pack_into("<i", b, len(b) - 10, len(b) - 10 - footer)
    write_corrupt("arrow_bigendian_footer.arrow", b)

    table = pa.table({"v": pa.array([[("a", 1), ("b", 2)]], pa.map_(pa.string(), pa.int32()))})
    sink = pa.BufferOutputStream()
    with pa.ipc.new_stream(sink, table.schema) as writer:
        writer.write_table(table)
    b = bytearray(sink.getvalue().to_pybytes())
    root = messages(b)[1][1]
    header = deref(b, field_at(b, root, 2))
    nodes = deref(b, field_at(b, header, 1)) + 4
    buffers = deref(b, field_at(b, header, 2)) + 4
    # The low byte of the end offset doubles as a validity bitmap, 0b10.
    struct.pack_into("<q", b, nodes + 16 + 8, 1)
    struct.pack_into("<qq", b, buffers + 32, i64(b, buffers + 16) + 4, 1)
    write_corrupt("arrow_null_entry.arrow", b)


def big_endian_stream():
    """A stream whose only message is a schema that says big-endian, then the end marker."""
    b = flatbuffers.Builder(256)
    b.StartObject(4)
    b.PrependInt16Slot(0, 1, 0)
    schema = b.EndObject()
    b.StartObject(4)
    b.PrependInt16Slot(0, 4, 0)
    b.PrependUint8Slot(1, 1, 0)
    b.PrependUOffsetTRelativeSlot(2, schema, 0)
    b.PrependInt64Slot(3, 0, 0)
    message = b.EndObject()
    b.Finish(message)
    meta = bytes(b.Output())
    meta += b"\x00" * (-len(meta) % 8)
    return struct.pack("<Ii", 0xFFFFFFFF, len(meta)) + meta + struct.pack("<Ii", 0xFFFFFFFF, 0)


def write_wide():
    table = pa.table(
        {
            "fixed": pa.array([b"q" * 9000], type=pa.binary(9000)),
            "instant": pa.array([0], type=pa.timestamp("ns", tz="+01:30")),
            "view": pa.array([[1]], type=pa.list_view(pa.int32())),
            "list": pa.array([[42]], type=pa.large_list(pa.int64())),
        }
    )
    with pa.OSFile(os.path.join(DATA, "arrow_wide.arrow"), "wb") as sink:
        with pa.ipc.new_stream(sink, table.schema) as writer:
            writer.write_table(table)


def main():
    rng = random.Random(20261207)
    cols = make_columns(rng)
    arrays = build_arrays(cols)
    write_rows("arrow_types.rows", cols)
    write_types("arrow_types_stream.arrow", arrays, cols, None, False)
    write_types("arrow_types_file.arrow", arrays, cols, None, True)
    write_types("arrow_types_lz4.arrow", arrays, cols, pa.ipc.IpcWriteOptions(compression="lz4"), False)
    write_types("arrow_types_zstd.arrow", arrays, cols, pa.ipc.IpcWriteOptions(compression="zstd"), False)
    write_errors()
    write_wide()


if __name__ == "__main__":
    main()
