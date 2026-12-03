"""Parquet VARIANT test files: values encoded by the Variant binary encoding spec, the files built with the Thrift
writer of gen_vectors.py (pyarrow writes no VARIANT) and read back by pyarrow as their two binaries; and each value as
the reader must give it, encoded by our value encoding."""

import struct
import sys
import tempfile
import threading
from pathlib import Path

PRIMITIVE = {
    "null": 0,
    "true": 1,
    "false": 2,
    "i8": 3,
    "i16": 4,
    "i32": 5,
    "i64": 6,
    "double": 7,
    "dec4": 8,
    "dec8": 9,
    "dec16": 10,
    "date": 11,
    "ts": 12,
    "tsntz": 13,
    "float": 14,
    "bin": 15,
    "str": 16,
    "time": 17,
    "tsn": 18,
    "tsnntz": 19,
    "uuid": 20,
}
INT_BYTES = {"i8": 1, "i16": 2, "i32": 4, "i64": 8}
DEC_BYTES = {"dec4": 4, "dec8": 8, "dec16": 16}
INLINE_MAX = 1000
BILLION = 10**9
MILLION = 10**6
SMALL = 1 << 8
DEEP = 2000
V_ARRAY = 3
STACK_BYTES = 64 << 20


def le(value, n, signed=False):
    return value.to_bytes(n, "little", signed=signed)


def leb(value):
    out = bytearray()
    while value >> 7:
        out.append(value & 0x7F | 0x80)
        value >>= 7
    out.append(value)
    return bytes(out)


def width(value):
    return next(n for n in (1, 2, 3, 4) if value < 1 << (8 * n))


def keys_of(value, keys):
    """Every object key under value, without recursion."""
    stack = [value]
    while stack:
        item = stack.pop()
        if item[0] == "obj":
            keys.update(item[1])
            stack.extend(item[1].values())
        elif item[0] == "arr":
            stack.extend(item[1])
    return keys


def v_meta(keys, *, reverse=False):
    names = sorted(keys, key=lambda k: k.encode(), reverse=reverse)
    data = b"".join(k.encode() for k in names)
    offsets = [0]
    for name in names:
        offsets.append(offsets[-1] + len(name.encode()))
    size = width(max(len(names), offsets[-1]))
    header = 1 | (0 if reverse else 1 << 4) | (size - 1) << 6
    meta = bytes([header]) + le(len(names), size) + b"".join(le(o, size) for o in offsets) + data
    return meta, {name: i for i, name in enumerate(names)}


def v_value(value, ids, *, forward=False):  # noqa: PLR0911 - one return per kind
    kind = value[0]
    if kind == "short":
        data = value[1].encode()
        return bytes([len(data) << 2 | 1]) + data
    if kind == "arr":
        return v_container(3, None, [v_value(item, ids, forward=forward) for item in value[1]], forward=forward)
    if kind == "obj":
        names = sorted(value[1], key=lambda k: k.encode())
        encoded = [v_value(value[1][k], ids, forward=forward) for k in names]
        return v_container(2, [ids[k] for k in names], encoded, forward=forward)
    head = bytes([PRIMITIVE[kind] << 2])
    if kind in ("null", "true", "false"):
        return head
    if kind in INT_BYTES:
        return head + le(value[1], INT_BYTES[kind], signed=True)
    if kind == "double":
        return head + struct.pack("<d", value[1])
    if kind == "float":
        return head + struct.pack("<f", value[1])
    if kind in DEC_BYTES:
        return head + bytes([value[2]]) + le(value[1], DEC_BYTES[kind], signed=True)
    if kind == "date":
        return head + le(value[1], 4, signed=True)
    if kind in ("ts", "tsntz", "time", "tsn", "tsnntz"):
        return head + le(value[1], 8, signed=True)
    if kind in ("bin", "str"):
        data = value[1] if kind == "bin" else value[1].encode()
        return head + le(len(data), 4) + data
    return head + value[1]  # uuid


def v_container(basic, field_ids, encoded, *, forward=False):
    """Values stored last first, so field offsets do not rise; forward, first first as the reader re-encodes them."""
    n = len(encoded)
    starts = [0] * n
    data = b""
    for i in range(n) if forward else reversed(range(n)):
        starts[i] = len(data)
        data += encoded[i]
    off_size = width(len(data))
    large = n >= SMALL
    count = le(n, 4 if large else 1)
    offsets = b"".join(le(s, off_size) for s in [*starts, len(data)])
    if basic == V_ARRAY:
        return bytes([3 | (int(large) << 2 | off_size - 1) << 2]) + count + offsets + data
    id_size = width(max(field_ids, default=0))
    ids = b"".join(le(i, id_size) for i in field_ids)
    return bytes([2 | (int(large) << 4 | (id_size - 1) << 2 | off_size - 1) << 2]) + count + ids + offsets + data


def limbs(magnitude):
    out = []
    while magnitude:
        out.append(magnitude % BILLION)
        magnitude //= BILLION
    return out


def ours(value):  # noqa: PLR0911 - one return per kind
    """value in our value encoding."""
    kind = value[0]
    if kind == "null":
        return b"\x00"
    if kind in ("true", "false"):
        return b"\x02" if kind == "true" else b"\x01"
    if kind in INT_BYTES:
        return b"\x03" + le(value[1], 8, signed=True)
    if kind == "double":
        return b"\x04" + struct.pack("<d", value[1])
    if kind == "float":
        return b"\x04" + struct.pack("<d", struct.unpack("<f", struct.pack("<f", value[1]))[0])
    if kind in DEC_BYTES:
        parts = limbs(abs(value[1]))
        sign = bytes([int(value[1] < 0)])
        return b"\x12" + sign + le(value[2], 8) + leb(len(parts)) + b"".join(le(p, 4) for p in parts)
    if kind == "date":
        return b"\x0c" + le(value[1], 8, signed=True)
    if kind in ("ts", "tsntz", "tsn", "tsnntz"):
        per = MILLION if kind in ("ts", "tsntz") else BILLION
        seconds, rest = divmod(value[1], per)
        body = le(seconds, 8, signed=True) + le(rest * (BILLION // per), 4)
        return (b"\x10" + body + bytes(6)) if kind in ("ts", "tsn") else b"\x0f" + body
    if kind == "time":
        return b"\x0d" + le(value[1] * 1000, 8)
    if kind in ("bin", "str", "short"):
        data = value[1] if kind == "bin" else value[1].encode()
        return (b"\x06" if kind == "bin" else b"\x05") + leb(len(data)) + data
    if kind == "uuid":
        return b"\x17" + value[1]
    if kind == "arr":
        body = b"".join(ours(item) for item in value[1])
        return b"\x07" + leb(len(value[1])) + leb(len(body)) + body
    names = sorted(value[1], key=lambda k: k.encode())
    body = b"".join(leb(len(k.encode())) + k.encode() + ours(value[1][k]) for k in names)
    return b"\x08" + leb(len(names)) + leb(len(body)) + body


def fnv(data):
    value = 0xCBF29CE484222325
    for byte in data:
        value = ((value ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return value


def expect_line(encoded, content=None):
    """A cell as the C test renders it: h and the encoding when inline, else L, tag, length and hash of the large
    value's content (a string's bytes, a container's body)."""
    tag = encoded[0]
    text = tag in (5, 6)
    big = len(content) > INLINE_MAX if text else len(encoded) > INLINE_MAX
    if not big:
        return "h" + encoded.hex()
    body = content if text else encoded[1:]
    return f"L{tag}:{len(body)}:{fnv(body):016x}"


def rows():
    deep = ("i8", 7)
    for _ in range(DEEP):
        deep = ("arr", [deep])
    nested = ("obj", {"inner": ("obj", {"list": ("arr", [("i8", 1), ("short", "two"), ("null",)])}), "n": ("i32", 3)})
    return [
        None,
        ("null",),
        ("true",),
        ("false",),
        ("i8", -128),
        ("i16", -30000),
        ("i32", 2**31 - 1),
        ("i64", -(2**63)),
        ("double", -1.5e300),
        ("float", 3.25),
        ("float", 0.1),
        ("dec4", -12345, 2),
        ("dec8", 10**17 + 3, 5),
        ("dec16", -(10**38 - 1), 38),
        ("dec16", 0, 3),
        ("date", -719162),
        ("ts", -1),
        ("tsntz", 1234567890123456),
        ("tsn", -1),
        ("tsnntz", 10**18 + 7),
        ("time", 86399999999),
        ("bin", bytes(range(256)) * 5),
        ("bin", b"\x00\x01"),
        ("str", "é" * 600),
        ("str", "ü long form"),
        ("short", "hello"),
        ("short", ""),
        ("uuid", bytes(range(16))),
        ("obj", {"b": ("i8", 1), "a": ("short", "x"), "ü": ("arr", [("true",), ("double", 2.5)]), "": ("null",)}),
        ("arr", [("i16", i) for i in range(300)]),
        ("obj", {f"k{i:03}": ("i8", i % 100) for i in range(300)}),
        deep,
        nested,
        ("arr", []),
        ("obj", {}),
    ]


REVERSED_ROW = 28  # its dictionary is unsorted: field ids do not follow name order


def encode_rows(values):
    out = []
    for index, value in enumerate(values):
        if value is None:
            out.append(None)
            continue
        meta, ids = v_meta(keys_of(value, set()), reverse=index == REVERSED_ROW)
        out.append((meta, v_value(value, ids)))
    return out


def page(data, count, levels=None):
    """A PLAIN data page v1; levels: the definition levels of an optional column, as RLE runs of one."""
    if levels is not None:
        runs = b"".join(bytes([2, level]) for level in levels)
        data = le(len(runs), 4) + runs + data
    return data, count


def variant_file(path, thrift, binaries, **layout):
    """Columns id (INT32) and v (an optional VARIANT group); binaries: (metadata, value) per row or None. Layout:
    value_first, annotate (false leaves the group a plain struct, for pyarrow, which refuses VARIANT)."""
    value_first = layout.get("value_first", False)
    annotate = layout.get("annotate", True)
    n = len(binaries)
    levels = [0 if b is None else 1 for b in binaries]
    order = ["value", "metadata"] if value_first else ["metadata", "value"]
    leaves = [([b"id"], 1, page(struct.pack(f"<{n}i", *range(n)), n))]
    for name in order:
        part = 0 if name == "metadata" else 1
        data = b"".join(le(len(b[part]), 4) + b[part] for b in binaries if b is not None)
        leaves.append(([b"v", name.encode()], 6, page(data, n, levels)))
    children = [thrift([(1, "i32", 6), (3, "i32", 0), (4, "str", name.encode())]) for name in order]
    variant = [(10, "struct", thrift([(16, "struct", thrift([]))]))] if annotate else []
    schema = [
        thrift([(4, "str", b"schema"), (5, "i32", 2)]),
        thrift([(1, "i32", 1), (3, "i32", 0), (4, "str", b"id")]),
        thrift([(3, "i32", 1), (4, "str", b"v"), (5, "i32", len(children)), *variant]),
        *children,
    ]
    body = b"PAR1"
    chunks = []
    total = 0
    for path_in_schema, physical, (data, count) in leaves:
        header = thrift(
            [
                (1, "i32", 0),
                (2, "i32", len(data)),
                (3, "i32", len(data)),
                (5, "struct", thrift([(1, "i32", count), (2, "i32", 0), (3, "i32", 3), (4, "i32", 3)])),
            ]
        )
        offset = len(body)
        body += header + data
        size = len(header) + len(data)
        total += size
        column = thrift(
            [
                (1, "i32", physical),
                (2, "list_i32", [0, 3]),
                (3, "list_str", path_in_schema),
                (4, "i32", 0),
                (5, "i64", count),
                (6, "i64", size),
                (7, "i64", size),
                (9, "i64", offset),
            ]
        )
        chunks.append(thrift([(2, "i64", offset), (3, "struct", column)]))
    group = thrift([(1, "list_struct", chunks), (2, "i64", total), (3, "i64", n)])
    footer = thrift([(1, "i32", 1), (2, "list_struct", schema), (3, "i64", n), (4, "list_struct", [group])])
    path.write_bytes(body + footer + struct.pack("<I", len(footer)) + b"PAR1")


def read_back(pq, thrift, binaries, value_first):
    """The same file without the annotation, read by pyarrow, holds the binaries."""
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / "plain.parquet"
        variant_file(path, thrift, binaries, value_first=value_first, annotate=False)
        table = pq.read_table(path)
        got = table.column("v").to_pylist()
    want = [None if b is None else {"metadata": b[0], "value": b[1]} for b in binaries]
    if [None if g is None else {"metadata": g["metadata"], "value": g["value"]} for g in got] != want:
        raise SystemExit("the VARIANT file reads back differently")


def bad_values():
    """One broken value each, named for the error it must give."""
    meta_ab, _ = v_meta({"a", "b"})
    dup = bytes([1, 2, 0, 1, 2]) + b"aa"  # unsorted dictionary holding "a" twice
    unsorted = bytes([1, 2, 0, 1, 2]) + b"ba"
    obj2 = bytes([2, 2, 0, 1, 0, 1, 2]) + v_value(("true",), {}) + v_value(("false",), {})
    shared = v_value(("i8", 1), {})
    for _ in range(30):
        # Two elements at the same offset: each level doubles the elements.
        shared = bytes([3, 2]) + bytes([0, 0, len(shared)]) + shared
    return {
        "dupkey": ("repeat or are out of order", dup, obj2),
        "order": ("repeat or are out of order", unsorted, obj2),
        "utf8": ("not UTF-8", meta_ab, bytes([2 << 2 | 1, 0xC3, 0x28])),
        "shared": ("share bytes", meta_ab, shared),
        "version": ("version other than 1", bytes([2, 0, 0]), v_value(("null",), {})),
        "type": ("primitive type above 20", meta_ab, bytes([21 << 2])),
        "trailing": ("bytes after its element", meta_ab, v_value(("null",), {}) + b"\x00"),
        "time": ("time outside a day", meta_ab, v_value(("time", 86400 * MILLION), {})),
        "offset": ("ends inside an element", meta_ab, bytes([3, 1, 0, 9]) + v_value(("null",), {})),
    }


def write(data, thrift, pq, seeds):
    """Runs in a thread with a large stack: the deep row recurses past the default one."""
    sys.setrecursionlimit(max(sys.getrecursionlimit(), 4 * DEEP + 100))
    threading.stack_size(STACK_BYTES)
    worker = threading.Thread(target=write_all, args=(data, thrift, pq, seeds))
    worker.start()
    worker.join()


def write_all(data, thrift, pq, seeds):
    values = rows()
    binaries = encode_rows(values)
    variant_file(data / "pq_variant.parquet", thrift, binaries)
    variant_file(data / "pq_variant_swapped.parquet", thrift, binaries, value_first=True)
    read_back(pq, thrift, binaries, False)
    read_back(pq, thrift, binaries, True)
    lines = []
    raw = []
    for value, pair in zip(values, binaries, strict=True):
        if value is None:
            lines.append("-")
            raw.append("-")
            continue
        content = None
        if value[0] in ("bin", "str", "short"):
            content = value[1] if value[0] == "bin" else value[1].encode()
        encoded = ours(value)
        # A VARIANT null is our null, as is a null cell.
        lines.append("-" if encoded == bytes(1) else expect_line(encoded, content))
        items = b"\x06" + leb(len(pair[0])) + pair[0] + b"\x06" + leb(len(pair[1])) + pair[1]
        raw.append(expect_line(b"\x07" + leb(2) + leb(len(items)) + items))
    (data / "pq_variant.expect").write_text("\n".join(lines) + "\n", newline="\n")
    (data / "pq_variant_raw.expect").write_text("\n".join(raw) + "\n", newline="\n")
    for name, (_, meta, value) in bad_values().items():
        variant_file(data / f"pq_variant_bad_{name}.parquet", thrift, [(meta, value)])
    small = [b for b, v in zip(binaries, values, strict=True) if b is None or len(b[0]) + len(b[1]) < SMALL]
    variant_file(seeds / "variant", thrift, small)
