"""Parquet files with nested columns (lists, maps, structs; legacy layouts written by hand) and each cell as the reader
must give it, encoded by our value encoding: a struct as a MAP by field name, a MAP with string keys as a MAP, any
other MAP as a LIST of [key, value] lists in file order."""

import hashlib
import struct
import sys

import pyarrow as pa
from gen_variant import expect_line, leb, v_meta, v_value
from gen_variant import ours as v_ours

DEEP = 50
WIDE = 1000
WIDE_ROWS = 48
LONG_KEY = 17000
VERY_DEEP = 700
HALF = 350
FUZZ_MAX_LEN = 4200  # past the 16,384 key bytes the reader's map sorter sees


class Struct(dict):
    pass


class Map(list):
    """(key, value) pairs in file order; string keys make a MAP, others a LIST of pairs."""

    def __init__(self, pairs=(), *, strings=True):
        super().__init__(pairs)
        self.strings = strings


def ours(value):
    if value is None:
        return b"\x00"
    if isinstance(value, bool):
        return b"\x02" if value else b"\x01"
    if isinstance(value, int):
        return b"\x03" + struct.pack("<q", value)
    if isinstance(value, float):
        return b"\x04" + struct.pack("<d", value)
    if isinstance(value, str):
        return b"\x05" + leb(len(value.encode())) + value.encode()
    if isinstance(value, bytes):
        return b"\x06" + leb(len(value)) + value
    if isinstance(value, Struct):
        return keyed(sorted((k.encode(), v) for k, v in value.items()))
    if isinstance(value, Map):
        if value.strings:
            return keyed(sorted((k.encode(), v) for k, v in value))
        return container(7, [ours([k, v]) for k, v in value])
    return container(7, [ours(item) for item in value])


def container(tag, items):
    body = b"".join(items)
    return bytes([tag]) + leb(len(items)) + leb(len(body)) + body


def keyed(pairs):
    return container(8, [leb(len(k)) + k + ours(v) for k, v in pairs])


def from_arrow(value, arrow_type):
    """A pyarrow value as the logical value above."""
    if value is None:
        return None
    if pa.types.is_map(arrow_type):
        pairs = [(from_arrow(k, arrow_type.key_type), from_arrow(v, arrow_type.item_type)) for k, v in value]
        return Map(pairs, strings=pa.types.is_string(arrow_type.key_type))
    if pa.types.is_struct(arrow_type):
        return Struct({f.name: from_arrow(value[f.name], f.type) for f in arrow_type})
    if pa.types.is_list(arrow_type) or pa.types.is_large_list(arrow_type):
        return [from_arrow(item, arrow_type.value_type) for item in value]
    return value


def cell(value):
    encoded = ours(value)
    if encoded == b"\x00":
        return "-"
    return expect_line(encoded, encoded[1:] if encoded[0] in (5, 6) else None)


def expect(rows):
    return "".join("|".join(cell(v) for v in row) + "\n" for row in rows)


def table_rows(table):
    columns = [[from_arrow(v, f.type) for v in table.column(i).to_pylist()] for i, f in enumerate(table.schema)]
    return [list(row) for row in zip(*columns, strict=True)]


def hits(row, period, phase):
    return row % period == phase


def text(seed, length):
    """Fixed letters for seed, so the files never change between runs."""
    out = ""
    while len(out) < length:
        out += hashlib.sha256(f"{seed}.{len(out)}".encode()).hexdigest()
    return out[:length]


def main_table():
    rows = 300
    ids, ints, ll, m, mm, mi, s, ls, big = ([] for _ in range(9))
    for r in range(rows):
        ids.append(r)
        items = [None if hits(r + i, 5, 0) else r * 10 + i for i in range(r % 4 + 1)]
        ints.append(None if hits(r, 7, 3) else [] if hits(r, 7, 4) else items)
        ll.append(
            [None if hits(n, 3, 2) else [f"s{r}.{i}.{j}" for j in range(n)] for i, n in enumerate(range(r % 3 + 1))]
        )
        keys = [f"k{(r * 7 + i * 13) % 50:02d}" for i in range(r % 6)]
        m.append(
            None if hits(r, 11, 5) else [(k, None if i == 1 else r + i) for i, k in enumerate(dict.fromkeys(keys))]
        )
        inner = [(f"z{(r + i) % 9}", [(f"y{(5 - j) % 6}", j) for j in range(i % 4)]) for i in range(r % 4)]
        mm.append([] if hits(r, 9, 1) else list(dict(inner).items()))
        mi.append([((r * 3 + i) % 17 - 8, f"v{i}") for i in range(r % 3)])
        fields = {"b": r, "a": None if hits(r, 3, 0) else f"a{r}", "c": [r, -r] if r % 2 else None}
        s.append(None if hits(r, 8, 6) else fields)
        ls.append([{"x": r + i, "y": None if i % 2 else f"y{i}"} for i in range(r % 3)] if r % 10 else None)
        big.append([text(f"{r}.{i}", 30) for i in range(60)] if hits(r, 50, 9) else [str(r)])
    return pa.table(
        {
            "id": pa.array(ids, pa.int64()),
            "l": pa.array(ints, pa.list_(pa.int32())),
            "ll": pa.array(ll, pa.list_(pa.list_(pa.string()))),
            "m": pa.array(m, pa.map_(pa.string(), pa.int64())),
            "mm": pa.array(mm, pa.map_(pa.string(), pa.map_(pa.string(), pa.int32()))),
            "mi": pa.array(mi, pa.map_(pa.int32(), pa.string())),
            "s": pa.array(s, pa.struct([("b", pa.int64()), ("a", pa.string()), ("c", pa.list_(pa.int64()))])),
            "ls": pa.array(ls, pa.list_(pa.struct([("x", pa.int64()), ("y", pa.string())]))),
            "big": pa.array(big, pa.list_(pa.string())),
        }
    )


def deep_table():
    arrow_type = pa.int64()
    for _ in range(DEEP):
        arrow_type = pa.list_(arrow_type)

    def nest(value, depth):
        return value if depth == 0 else [nest(value, depth - 1)] if value is not None or depth % 2 else []

    values = [nest(r, DEEP) for r in range(5)] + [None, nest(None, DEEP)]
    return pa.table({"d": pa.array(values, arrow_type)})


def wide_table():
    fields = [(f"f{i:04d}", pa.int64()) for i in range(WIDE)]
    rows = [
        [{name: r * WIDE + i for i, (name, _) in enumerate(fields)} for _ in range(1 + r % 2)] for r in range(WIDE_ROWS)
    ]
    return pa.table({"w": pa.array(rows, pa.list_(pa.struct(fields)))})


def map_sort_table():
    """Maps past the reader's window: many keys, and long keys that tie on their first 16,384 bytes."""
    many = [(text(i, 1 + i % 20), i) for i in range(3000)]
    many = list(dict(many).items())
    stem = "q" * (LONG_KEY - 3)
    long = [(stem + f"{(i * 7) % 12:03d}", i) for i in range(12)] + [(stem[:16384], 99), ("a", 1)]
    return pa.table({"m": pa.array([many, long, []], pa.map_(pa.string(), pa.int64()))})


# Thrift ids of the hand-built files.
REQUIRED, OPTIONAL, REPEATED = 0, 1, 2
BOOLEAN, INT32, INT64, FLOAT, DOUBLE, BYTE_ARRAY, FIXED = 0, 1, 2, 4, 5, 6, 7
PACKED = {INT32: "<i", INT64: "<q", FLOAT: "<f", DOUBLE: "<d"}
UTF8, MAP, MAP_KEY_VALUE, LIST = 0, 1, 2, 3


def rle_levels(levels, top):
    """Levels as RLE runs of one, behind their 4-byte length."""
    width = (top.bit_length() + 7) // 8
    body = b"".join(leb(2) + level.to_bytes(width, "little") for level in levels)
    return struct.pack("<I", len(body)) + body


def plain(values, physical):
    if physical == BOOLEAN:
        return bytes(sum(int(v) << i for i, v in enumerate(values[k : k + 8])) for k in range(0, len(values), 8))
    if physical in PACKED:
        return b"".join(struct.pack(PACKED[physical], v) for v in values)
    if physical == FIXED:
        return b"".join(values)
    data = [v if isinstance(v, bytes) else v.encode() for v in values]
    return b"".join(struct.pack("<I", len(v)) + v for v in data)


def element(name, repetition, physical=None, children=None, converted=None):
    fields = []
    if physical is not None:
        fields.append((1, "i32", physical))
    fields += [(3, "i32", repetition), (4, "str", name.encode())]
    if children is not None:
        fields.append((5, "i32", children))
    if converted is not None:
        fields.append((6, "i32", converted))
    return fields


def hand_file(path, thrift, schema, leaves, rows):
    """One row group of one PLAIN v1 page per leaf; leaves: (path, physical, max_def, max_rep, [(def, rep, value)])."""
    body = bytearray(b"PAR1")
    chunks = []
    for names, physical, max_def, max_rep, records in leaves:
        page = b""
        if max_rep:
            page += rle_levels([r for _, r, _ in records], max_rep)
        if max_def:
            page += rle_levels([d for d, _, _ in records], max_def)
        page += plain([v for d, _, v in records if d == max_def], physical)
        header = thrift(
            [
                (1, "i32", 0),
                (2, "i32", len(page)),
                (3, "i32", len(page)),
                (5, "struct", thrift([(1, "i32", len(records)), (2, "i32", 0), (3, "i32", 3), (4, "i32", 3)])),
            ]
        )
        offset = len(body)
        body += header + page
        column = thrift(
            [
                (1, "i32", physical),
                (2, "list_i32", [0, 3]),
                (3, "list_str", [n.encode() for n in names]),
                (4, "i32", 0),
                (5, "i64", len(records)),
                (6, "i64", len(header) + len(page)),
                (7, "i64", len(header) + len(page)),
                (9, "i64", offset),
            ]
        )
        chunks.append(thrift([(2, "i64", offset), (3, "struct", column)]))
    group = thrift([(1, "list_struct", chunks), (2, "i64", len(body) - 4), (3, "i64", rows)])
    schema = [thrift(element("schema", REQUIRED, children=sum(1 for e in schema if e[1])))] + [
        thrift(e[0]) for e in schema
    ]
    footer = thrift([(1, "i32", 1), (2, "list_struct", schema), (3, "i64", rows), (4, "list_struct", [group])])
    path.write_bytes(bytes(body) + footer + struct.pack("<I", len(footer)) + b"PAR1")


def legacy_file(path, thrift):
    """The backward-compatibility layouts: 2-level lists of a primitive, of a group named array or <list>_tuple, of a
    two-field group, a bare repeated field, a MAP of MAP_KEY_VALUE, a 3-level list with null items, and a map whose
    outer group carries MAP_KEY_VALUE."""
    # (element fields, top-level column?)
    schema = [
        (element("a", OPTIONAL, children=1, converted=LIST), True),
        (element("array", REPEATED, INT32), False),
        (element("b", OPTIONAL, children=1, converted=LIST), True),
        (element("array", REPEATED, children=1), False),
        (element("x", REQUIRED, INT32), False),
        (element("c", OPTIONAL, children=1, converted=LIST), True),
        (element("c_tuple", REPEATED, children=1), False),
        (element("y", REQUIRED, INT32), False),
        (element("d", OPTIONAL, children=1, converted=LIST), True),
        (element("bag", REPEATED, children=2), False),
        (element("z", REQUIRED, INT32), False),
        (element("w", REQUIRED, INT32), False),
        (element("e", REPEATED, INT32), True),
        (element("f", OPTIONAL, children=1, converted=MAP), True),
        (element("map", REPEATED, children=2, converted=MAP_KEY_VALUE), False),
        (element("key", REQUIRED, BYTE_ARRAY, converted=UTF8), False),
        (element("value", OPTIONAL, INT32), False),
        (element("g", OPTIONAL, children=1, converted=LIST), True),
        (element("list", REPEATED, children=1), False),
        (element("element", OPTIONAL, INT32), False),
        (element("h", OPTIONAL, children=1, converted=MAP_KEY_VALUE), True),
        (element("map", REPEATED, children=2), False),
        (element("key", REQUIRED, BYTE_ARRAY, converted=UTF8), False),
        (element("value", OPTIONAL, INT32), False),
    ]
    leaves = [
        (["a", "array"], INT32, 2, 1, [(2, 0, 1), (2, 1, 2), (1, 0, 0), (0, 0, 0), (2, 0, 3)]),
        (["b", "array", "x"], INT32, 2, 1, [(2, 0, 1), (0, 0, 0), (1, 0, 0), (2, 0, 2), (2, 1, 3)]),
        (["c", "c_tuple", "y"], INT32, 2, 1, [(2, 0, 5), (1, 0, 0), (2, 0, 6), (0, 0, 0)]),
        (["d", "bag", "z"], INT32, 2, 1, [(2, 0, 1), (2, 0, 3), (2, 1, 5), (1, 0, 0), (0, 0, 0)]),
        (["d", "bag", "w"], INT32, 2, 1, [(2, 0, 2), (2, 0, 4), (2, 1, 6), (1, 0, 0), (0, 0, 0)]),
        (["e"], INT32, 1, 1, [(1, 0, 7), (1, 1, 8), (0, 0, 0), (1, 0, 9), (0, 0, 0)]),
        (["f", "map", "key"], BYTE_ARRAY, 2, 1, [(2, 0, "b"), (2, 1, "a"), (1, 0, ""), (0, 0, ""), (2, 0, "z")]),
        (["f", "map", "value"], INT32, 3, 1, [(3, 0, 1), (2, 1, 0), (1, 0, 0), (0, 0, 0), (3, 0, 2)]),
        (["g", "list", "element"], INT32, 3, 1, [(3, 0, 1), (2, 1, 0), (1, 0, 0), (0, 0, 0), (2, 0, 0)]),
        (["h", "map", "key"], BYTE_ARRAY, 2, 1, [(2, 0, "k"), (0, 0, ""), (1, 0, ""), (2, 0, "j"), (2, 1, "i")]),
        (["h", "map", "value"], INT32, 3, 1, [(3, 0, 4), (0, 0, 0), (1, 0, 0), (2, 0, 0), (3, 1, 5)]),
    ]
    hand_file(path, thrift, schema, leaves, 4)
    return [
        [
            [1, 2],
            [Struct(x=1)],
            [Struct(y=5)],
            [Struct(z=1, w=2)],
            [7, 8],
            Map([("b", 1), ("a", None)]),
            [1, None],
            Map([("k", 4)]),
        ],
        [[], None, [], [Struct(z=3, w=4), Struct(z=5, w=6)], [], Map(), [], None],
        [None, [], [Struct(y=6)], [], [9], None, None, Map()],
        [[3], [Struct(x=2), Struct(x=3)], None, None, [], Map([("z", 2)]), [None], Map([("j", None), ("i", 5)])],
    ]


def very_deep_file(path, thrift):
    """Lists 700 deep, past the window's 8,192 key bytes: groups g0 to g698 repeat, and the last holds a repeated v
    and a required w."""
    sys.setrecursionlimit(10 * VERY_DEEP)
    groups = VERY_DEEP - 1
    schema = [(element(f"g{k}", REPEATED, children=1 if k < groups - 1 else 2), k == 0) for k in range(groups)]
    schema += [(element("v", REPEATED, INT32), False), (element("w", REQUIRED, INT32), False)]
    names = [f"g{k}" for k in range(groups)]
    full, item = VERY_DEEP, VERY_DEEP - 1
    v = [(full, 0, 1), (full, 0, 2), (full, full, 3), (0, 0, 0), (full, 0, 4), (full, 1, 5), (HALF, 0, 0), (item, 0, 0)]
    w = [(item, 0, 10), (item, 0, 20), (0, 0, 0), (item, 0, 40), (item, 1, 50), (HALF, 0, 0), (item, 0, 60)]
    leaves = [([*names, "v"], INT32, full, full, v), ([*names, "w"], INT32, item, item, w)]
    hand_file(path, thrift, schema, leaves, 6)

    def chain(items, tail):
        for k in range(items - 1, -1, -1):
            tail = [Struct({f"g{k + 1}": tail})]
        return tail

    def leaf(values, w_value):
        return chain(groups - 1, [Struct(v=values, w=w_value)])

    return [
        [leaf([1], 10)],
        [leaf([2, 3], 20)],
        [[]],
        [leaf([4], 40) + leaf([5], 50)],
        [chain(HALF, [])],
        [leaf([], 60)],
    ]


def shredded_file(path, thrift, plain_path=None):
    """Shredded VARIANTs: v an object with a typed field a, a typed list t of strings, and other fields in its value; w
    a list of unshredded VARIANTs; p shredded as an int32. Also the rows read raw, each VARIANT [metadata, value] with
    what was shredded re-encoded (integers as int64, values in field order), and at plain_path those binaries
    unshredded, which must read as the shredded file does."""
    variant = thrift([(16, "struct", thrift([]))])
    meta, ids = v_meta(["a", "t", "z"])

    def var(value):
        return v_value(value, ids)

    schema = [
        ([*element("v", OPTIONAL, children=3), (10, "struct", variant)], True),
        (element("metadata", REQUIRED, BYTE_ARRAY), False),
        (element("value", OPTIONAL, BYTE_ARRAY), False),
        (element("typed_value", OPTIONAL, children=2), False),
        (element("a", REQUIRED, children=2), False),
        (element("value", OPTIONAL, BYTE_ARRAY), False),
        (element("typed_value", OPTIONAL, INT32), False),
        (element("t", REQUIRED, children=2), False),
        (element("value", OPTIONAL, BYTE_ARRAY), False),
        (element("typed_value", OPTIONAL, children=1, converted=LIST), False),
        (element("list", REPEATED, children=1), False),
        (element("element", REQUIRED, children=2), False),
        (element("value", OPTIONAL, BYTE_ARRAY), False),
        (element("typed_value", OPTIONAL, BYTE_ARRAY, converted=UTF8), False),
        (element("w", OPTIONAL, children=1, converted=LIST), True),
        (element("list", REPEATED, children=1), False),
        ([*element("element", OPTIONAL, children=2), (10, "struct", variant)], False),
        (element("metadata", REQUIRED, BYTE_ARRAY), False),
        (element("value", REQUIRED, BYTE_ARRAY), False),
        ([*element("p", OPTIONAL, children=3), (10, "struct", variant)], True),
        (element("metadata", REQUIRED, BYTE_ARRAY), False),
        (element("value", OPTIONAL, BYTE_ARRAY), False),
        (element("typed_value", OPTIONAL, INT32), False),
    ]
    elem = ["v", "typed_value", "t", "typed_value", "list", "element"]
    leaves = [
        (["v", "metadata"], BYTE_ARRAY, 1, 0, [(1, 0, meta), (1, 0, meta), (0, 0, b""), (1, 0, meta)]),
        (
            ["v", "value"],
            BYTE_ARRAY,
            2,
            0,
            [(2, 0, var(("obj", {"z": ("true",)}))), (2, 0, var(("short", "str"))), (0, 0, b""), (1, 0, b"")],
        ),
        (
            ["v", "typed_value", "a", "value"],
            BYTE_ARRAY,
            3,
            0,
            [(2, 0, b""), (1, 0, b""), (0, 0, b""), (3, 0, var(("short", "hello")))],
        ),
        (["v", "typed_value", "a", "typed_value"], INT32, 3, 0, [(3, 0, 1), (1, 0, 0), (0, 0, 0), (2, 0, 0)]),
        (["v", "typed_value", "t", "value"], BYTE_ARRAY, 3, 0, [(2, 0, b""), (1, 0, b""), (0, 0, b""), (2, 0, b"")]),
        (
            [*elem, "value"],
            BYTE_ARRAY,
            5,
            1,
            [(4, 0, b""), (5, 1, var(("null",))), (1, 0, b""), (0, 0, b""), (2, 0, b"")],
        ),
        ([*elem, "typed_value"], BYTE_ARRAY, 5, 1, [(5, 0, "x"), (4, 1, ""), (1, 0, ""), (0, 0, ""), (2, 0, "")]),
        (
            ["w", "list", "element", "metadata"],
            BYTE_ARRAY,
            3,
            1,
            [(3, 0, meta), (2, 1, b""), (1, 0, b""), (0, 0, b""), (3, 0, meta)],
        ),
        (
            ["w", "list", "element", "value"],
            BYTE_ARRAY,
            3,
            1,
            [
                (3, 0, var(("obj", {"z": ("i8", 1)}))),
                (2, 1, b""),
                (1, 0, b""),
                (0, 0, b""),
                (3, 0, var(("short", "s"))),
            ],
        ),
        (["p", "metadata"], BYTE_ARRAY, 1, 0, [(1, 0, meta), (1, 0, meta), (0, 0, b""), (1, 0, meta)]),
        (["p", "value"], BYTE_ARRAY, 2, 0, [(1, 0, b""), (2, 0, var(("short", "q"))), (0, 0, b""), (1, 0, b"")]),
        (["p", "typed_value"], INT32, 2, 0, [(2, 0, 7), (1, 0, 0), (0, 0, 0), (1, 0, 0)]),
    ]
    hand_file(path, thrift, schema, leaves, 4)
    rows = [
        [Struct(a=1, t=["x", None], z=True), [Struct(z=1), None], 7],
        ["str", [], "q"],
        [None, None, None],
        [Struct(a="hello"), ["s"], None],
    ]
    obj = {"a": ("i64", 1), "t": ("arr", [("short", "x"), ("null",)]), "z": ("true",)}
    v = [v_value(("obj", obj), ids, forward=True), var(("short", "str")), None, var(("obj", {"a": ("short", "hello")}))]
    p = [var(("i64", 7)), var(("short", "q")), None, var(("null",))]
    w = [[var(("obj", {"z": ("i8", 1)})), None], [], None, [var(("short", "s"))]]

    def pair(value):
        return None if value is None else [meta, value]

    raw = [[pair(x), None if y is None else [pair(e) for e in y], pair(z)] for x, y, z in zip(v, w, p, strict=True)]
    if plain_path is not None:
        top = [(1, 0, meta), (1, 0, meta), (0, 0, b""), (1, 0, meta)]
        plain_schema = [
            ([*element("v", OPTIONAL, children=2), (10, "struct", variant)], True),
            (element("metadata", REQUIRED, BYTE_ARRAY), False),
            (element("value", REQUIRED, BYTE_ARRAY), False),
            *schema[14:19],
            ([*element("p", OPTIONAL, children=2), (10, "struct", variant)], True),
            (element("metadata", REQUIRED, BYTE_ARRAY), False),
            (element("value", REQUIRED, BYTE_ARRAY), False),
        ]
        plain_leaves = [
            (["v", "metadata"], BYTE_ARRAY, 1, 0, top),
            (["v", "value"], BYTE_ARRAY, 1, 0, [(0, 0, b"") if x is None else (1, 0, x) for x in v]),
            *leaves[7:9],
            (["p", "metadata"], BYTE_ARRAY, 1, 0, top),
            (["p", "value"], BYTE_ARRAY, 1, 0, [(0, 0, b"") if x is None else (1, 0, x) for x in p]),
        ]
        hand_file(plain_path, thrift, plain_schema, plain_leaves, 4)
    return rows, raw


def typed_file(data, thrift):
    """A VARIANT shredded as an object of each primitive type, its rows read and read raw; and the raw binaries
    unshredded, which must read as the shredded file does."""
    variant = thrift([(16, "struct", thrift([]))])

    def logical(kind, fields):
        return (10, "struct", thrift([(kind, "struct", thrift(fields))]))

    def unit(code):
        return (2, "struct", thrift([(code, "struct", thrift([]))]))

    utf8 = [(6, "i32", UTF8)]
    big = -(10**30 + 7)
    fields = [
        ("b", BOOLEAN, [], True, ("true",), ("true",)),
        (
            "d16",
            FIXED,
            [(6, "i32", 5), (7, "i32", 5), (8, "i32", 38)],
            big.to_bytes(16, "big", signed=True),
            ("dec16", big, 5),
            ("dec16", big, 5),
        ),
        ("d4", INT32, [(6, "i32", 5), (7, "i32", 2), (8, "i32", 9)], -12345, ("dec4", -12345, 2), ("dec4", -12345, 2)),
        (
            "d8",
            INT64,
            [(6, "i32", 5), (7, "i32", 3), (8, "i32", 18)],
            123456789012345,
            ("dec8", 123456789012345, 3),
            ("dec8", 123456789012345, 3),
        ),
        ("dt", INT32, [(6, "i32", 6)], 19000, ("date", 19000), ("date", 19000)),
        ("f", FLOAT, [], 1.5, ("float", 1.5), ("double", 1.5)),
        ("g", DOUBLE, [], -2.25, ("double", -2.25), ("double", -2.25)),
        ("s", BYTE_ARRAY, utf8, "s" * 70, ("str", "s" * 70), ("str", "s" * 70)),
        (
            "t",
            INT64,
            [logical(7, [(1, "bool", False), unit(2)])],
            3723000001,
            ("time", 3723000001),
            ("time", 3723000001),
        ),
        ("u", FIXED, [logical(14, [])], bytes(range(16)), ("uuid", bytes(range(16))), ("uuid", bytes(range(16)))),
        ("x", BYTE_ARRAY, [], b"\x00\xff", ("bin", b"\x00\xff"), ("bin", b"\x00\xff")),
        ("y", INT64, [(6, "i32", 10)], 1700000000123456, ("ts", 1700000000123456), ("ts", 1700000000123456)),
        (
            "z",
            INT64,
            [logical(8, [(1, "bool", False), unit(3)])],
            1700000000123456789,
            ("tsnntz", 1700000000123456789),
            ("tsnntz", 1700000000123456789),
        ),
    ]
    meta, ids = v_meta([f[0] for f in fields])
    schema = [
        ([*element("v", OPTIONAL, children=2), (10, "struct", variant)], True),
        (element("metadata", REQUIRED, BYTE_ARRAY), False),
        (element("typed_value", OPTIONAL, children=len(fields)), False),
    ]
    leaves = [(["v", "metadata"], BYTE_ARRAY, 1, 0, [(1, 0, meta)])]
    for name, physical, annotation, value, _, _ in fields:
        leaf = sorted([(1, "i32", physical), (3, "i32", OPTIONAL), (4, "str", b"typed_value"), *annotation])
        if physical == FIXED:
            leaf = sorted([*leaf, (2, "i32", 16)])
        schema += [(element(name, REQUIRED, children=1), False), (leaf, False)]
        leaves.append((["v", "typed_value", name, "typed_value"], physical, 3, 0, [(3, 0, value)]))
    hand_file(data / "pq_variant_typed.parquet", thrift, schema, leaves, 1)
    value = v_value(("obj", {f[0]: f[5] for f in fields}), ids, forward=True)
    line = expect_line(v_ours(("obj", {f[0]: f[4] for f in fields})))
    (data / "pq_variant_typed.expect").write_text(line + "\n", newline="\n")
    (data / "pq_variant_typed_raw.expect").write_text(expect([[[meta, value]]]), newline="\n")
    plain_schema = [*schema[:2], (element("value", REQUIRED, BYTE_ARRAY), False)]
    plain_schema[0] = ([*element("v", OPTIONAL, children=2), (10, "struct", variant)], True)
    plain_leaves = [leaves[0], (["v", "value"], BYTE_ARRAY, 1, 0, [(1, 0, value)])]
    hand_file(data / "pq_variant_typed_plain.parquet", thrift, plain_schema, plain_leaves, 1)


def shredded_bad_files(data, thrift):
    """A value beside a typed primitive; a value object that repeats a shredded field, also one the unsorted fields
    put out of order; a metadata without a shredded field's name."""
    variant = thrift([(16, "struct", thrift([]))])
    meta, ids = v_meta(["a"])
    prim = [
        ([*element("p", OPTIONAL, children=3), (10, "struct", variant)], True),
        (element("metadata", REQUIRED, BYTE_ARRAY), False),
        (element("value", OPTIONAL, BYTE_ARRAY), False),
        (element("typed_value", OPTIONAL, INT32), False),
    ]
    leaves = [
        (["p", "metadata"], BYTE_ARRAY, 1, 0, [(1, 0, meta)]),
        (["p", "value"], BYTE_ARRAY, 2, 0, [(2, 0, v_value(("short", "q"), ids))]),
        (["p", "typed_value"], INT32, 2, 0, [(2, 0, 7)]),
    ]
    hand_file(data / "pq_variant_bad_both.parquet", thrift, prim, leaves, 1)
    obj = [
        ([*element("v", OPTIONAL, children=3), (10, "struct", variant)], True),
        (element("metadata", REQUIRED, BYTE_ARRAY), False),
        (element("value", OPTIONAL, BYTE_ARRAY), False),
        (element("typed_value", OPTIONAL, children=1), False),
        (element("a", REQUIRED, children=1), False),
        (element("typed_value", OPTIONAL, INT32), False),
    ]
    leaves = [
        (["v", "metadata"], BYTE_ARRAY, 1, 0, [(1, 0, meta)]),
        (["v", "value"], BYTE_ARRAY, 2, 0, [(2, 0, v_value(("obj", {"a": ("i8", 1)}), ids))]),
        (["v", "typed_value", "a", "typed_value"], INT32, 3, 0, [(3, 0, 2)]),
    ]
    hand_file(data / "pq_variant_bad_dup.parquet", thrift, obj, leaves, 1)
    unsorted = [
        ([*element("v", OPTIONAL, children=3), (10, "struct", variant)], True),
        (element("metadata", REQUIRED, BYTE_ARRAY), False),
        (element("value", OPTIONAL, BYTE_ARRAY), False),
        (element("typed_value", OPTIONAL, children=2), False),
        (element("b", REQUIRED, children=1), False),
        (element("typed_value", OPTIONAL, INT32), False),
        (element("a", REQUIRED, children=1), False),
        (element("typed_value", OPTIONAL, INT32), False),
    ]
    two, two_ids = v_meta(["a", "b"])
    leaves = [
        (["v", "metadata"], BYTE_ARRAY, 1, 0, [(1, 0, two)]),
        (["v", "value"], BYTE_ARRAY, 2, 0, [(2, 0, v_value(("obj", {"a": ("i8", 1)}), two_ids))]),
        (["v", "typed_value", "b", "typed_value"], INT32, 3, 0, [(3, 0, 5)]),
        (["v", "typed_value", "a", "typed_value"], INT32, 3, 0, [(3, 0, 2)]),
    ]
    hand_file(data / "pq_variant_bad_unsorted.parquet", thrift, unsorted, leaves, 1)
    # Read raw: the field's id is looked up in a metadata that lacks its name.
    other, _ = v_meta(["b"])
    leaves = [
        (["v", "metadata"], BYTE_ARRAY, 1, 0, [(1, 0, other)]),
        (["v", "value"], BYTE_ARRAY, 2, 0, [(1, 0, b"")]),
        (["v", "typed_value", "a", "typed_value"], INT32, 3, 0, [(3, 0, 2)]),
    ]
    hand_file(data / "pq_variant_bad_name.parquet", thrift, obj, leaves, 1)


def bad_files(data, thrift):
    """Each breaks one rule: a struct that repeats a field name, a MAP that repeats a key, leaves that disagree on a
    row, and a repetition level with no list item before it."""
    pair = [
        (element("s", OPTIONAL, children=2), True),
        (element("k", OPTIONAL, INT32), False),
        (element("k", OPTIONAL, INT32), False),
    ]
    leaves = [(["s", "k"], INT32, 2, 0, [(2, 0, 1)]), (["s", "k"], INT32, 2, 0, [(2, 0, 2)])]
    hand_file(data / "pq_nested_bad_field.parquet", thrift, pair, leaves, 1)
    two = [
        (element("s", OPTIONAL, children=2), True),
        (element("a", OPTIONAL, INT32), False),
        (element("b", REPEATED, INT32), False),
    ]
    leaves = [(["s", "a"], INT32, 2, 0, [(2, 0, 1), (0, 0, 0)]), (["s", "b"], INT32, 2, 1, [(2, 0, 1), (1, 0, 0)])]
    hand_file(data / "pq_nested_bad_disagree.parquet", thrift, two, leaves, 2)
    leaves = [(["s", "a"], INT32, 2, 0, [(2, 0, 1)]), (["s", "b"], INT32, 2, 1, [(1, 0, 0), (2, 1, 3)])]
    hand_file(data / "pq_nested_bad_rep.parquet", thrift, two, leaves, 1)


def write(data, thrift, pq, seeds):
    files = {
        "pq_nested.parquet": {"compression": "snappy", "row_group_size": 64, "data_page_size": 512},
        "pq_nested_v2.parquet": {
            "compression": "zstd",
            "data_page_version": "2.0",
            "row_group_size": 100,
            "use_dictionary": False,
        },
    }
    table = main_table()
    for name, options in files.items():
        pq.write_table(table, data / name, **options)
        if pq.read_table(data / name) != table:
            raise SystemExit(f"{name} reads back differently")
    (data / "pq_nested.expect").write_text(expect(table_rows(table)), newline="\n")
    deep = deep_table()
    pq.write_table(deep, data / "pq_nested_deep.parquet")
    (data / "pq_nested_deep.expect").write_text(expect(table_rows(deep)), newline="\n")
    nested = wide_table()
    pq.write_table(nested, data / "pq_nested_wide.parquet", use_dictionary=False, compression="none", row_group_size=32)
    (data / "pq_nested_wide.expect").write_text(expect(table_rows(nested)), newline="\n")
    # The flat file holds as many bytes of int64 values as the nested file has bytes.
    flat = pa.table({"v": pa.array(range((data / "pq_nested_wide.parquet").stat().st_size // 8 - 512), pa.int64())})
    pq.write_table(flat, data / "pq_flat_equal.parquet", use_dictionary=False, compression="none", row_group_size=65536)
    sort = map_sort_table()
    pq.write_table(sort, data / "pq_nested_mapsort.parquet", compression="zstd")
    (data / "pq_nested_mapsort.expect").write_text(expect(table_rows(sort)), newline="\n")
    dup = pa.table({"m": pa.array([[("a", 1)], [("b", 1), ("a", 2), ("b", 3)]], pa.map_(pa.string(), pa.int64()))})
    pq.write_table(dup, data / "pq_nested_bad_dupkey.parquet")
    rows = legacy_file(data / "pq_nested_legacy.parquet", thrift)
    (data / "pq_nested_legacy.expect").write_text(expect(rows), newline="\n")
    back = table_rows(pq.read_table(data / "pq_nested_legacy.parquet"))
    if expect(back) != expect(rows):
        raise SystemExit(f"pq_nested_legacy.parquet reads back as {back}")
    rows = very_deep_file(data / "pq_nested_very_deep.parquet", thrift)
    (data / "pq_nested_very_deep.expect").write_text(expect(rows), newline="\n")
    rows, raw = shredded_file(data / "pq_variant_shred.parquet", thrift, data / "pq_variant_shred_plain.parquet")
    (data / "pq_variant_shred.expect").write_text(expect(rows), newline="\n")
    (data / "pq_variant_shred_raw.expect").write_text(expect(raw), newline="\n")
    bad_files(data, thrift)
    shredded_bad_files(data, thrift)
    typed_file(data, thrift)
    shredded_file(seeds / "shredded", thrift)
    seed = table.select(["l", "m", "s", "ls"]).slice(0, 8)
    pq.write_table(seed, seeds / "nested", compression="none", row_group_size=4, data_page_size=64, store_schema=False)
    if (seeds / "nested").stat().st_size > FUZZ_MAX_LEN:
        raise SystemExit("seed nested is above the fuzzer's length")
