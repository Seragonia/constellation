"""Arrow both ways: pyarrow reads a result through the PyCapsule stream and gives every byte back, and COPY reads
pyarrow data bound with bind_arrow."""

import datetime
import decimal
import gc
import io
import uuid

import constellation as cn
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

# COPY runs only on the engine, because the test stub refuses cn_bind_arrow_source.
engine_only = pytest.mark.skipif(cn.version().startswith("constellation-stub"), reason="needs the engine")


@pytest.fixture
def db():
    with cn.open() as database:
        yield database


def test_pyarrow_reads_a_result(db):
    # CN_TEST(u_py_capsule)
    # In ERROR mode each array counts against the statement's credit (two batches by default) until pyarrow drops it.
    with db.connect() as conn, conn.execute("UNWIND range(1, 3000) AS i RETURN i") as result:
        result.arrow_large_values = cn.ARROW_ERROR
        reader = pa.RecordBatchReader.from_stream(result)
        assert reader.schema.names == ["i"]
        rows = last = 0
        for batch in reader:
            assert db.memory_stats()["result_bytes"] > 0
            rows += batch.num_rows
            last = batch.column(0)[-1].as_py()
        assert (rows, last) == (3000, 3000)
        del batch, reader
    gc.collect()
    assert db.memory_stats()["result_bytes"] == 0


@engine_only
def test_pyarrow_keeps_a_whole_result(db):
    # The default copies every array into host memory: a table of many batches takes no credit of the result.
    query = "UNWIND range(1, 100000) AS i RETURN i, 'n' + toString(i) AS s, CASE WHEN i % 2 = 0 THEN i END AS e"
    with db.connect() as conn, conn.execute(query) as result:
        table = pa.table(result)
        assert db.memory_stats()["result_bytes"] == 0
    assert table.num_rows == 100000 and table.column("i").num_chunks > 16
    assert table.column("i").to_pylist() == list(range(1, 100001))
    assert table.column("s").to_pylist()[-1] == "n100000"
    assert table.column("e").null_count == 50000
    assert table.to_pandas()["i"].sum() == 5000050000


@pytest.mark.parametrize("large_values", [cn.ARROW_REFERENCE, cn.ARROW_HOST])
def test_strings_through_either_allocator(db, large_values):
    # REFERENCE gives every string column as {value, handle, length}. The handle is null for a value that is inline.
    with db.connect() as conn, conn.execute("RETURN $a AS a, $b AS b", {"a": "été", "b": 7}) as result:
        result.arrow_large_values = large_values
        table = pa.table(result)
        a = {"value": "été", "handle": None, "length": 5} if large_values == cn.ARROW_REFERENCE else "été"
        assert table.to_pylist() == [{"a": a, "b": 7}]
        del table
    gc.collect()
    assert db.memory_stats()["result_bytes"] == 0


def test_a_stream_keeps_its_result(db):
    # The result and its statement have no other owner than the stream while the consumer reads it.
    with db.connect() as conn:
        reader = pa.RecordBatchReader.from_stream(conn.execute("UNWIND range(1, 5000) AS i RETURN i"))
        gc.collect()
        assert reader.read_all().column("i").to_pylist() == list(range(1, 5001))
        del reader
        gc.collect()
        handles = db.open_handles()
        assert (handles["statement"], handles["result"], handles["batch"]) == (0, 0, 0)


def test_capsule_dropped_unread(db):
    with db.connect() as conn, conn.execute("UNWIND range(1, 10) AS i RETURN i") as result:
        capsule = result.__arrow_c_stream__()
        del capsule
    assert db.memory_stats()["result_bytes"] == 0


def copied(conn, data, options=""):
    """COPY data into P nodes through cn_bind_arrow_source: rows read, nodes loaded and rows rejected."""
    with conn.prepare(f"COPY P FROM $rows {{format: 'arrow_c', key: 'id'{options}}}") as stmt:
        stmt.bind_arrow("rows", data)
        with stmt.execute() as result:
            row = result.fetchall()[0]
    return row[0], row[1], row[4]


def fetched(conn, query, params=None):
    with conn.execute(query, params) as result:
        return result.fetchall()


@engine_only
def test_copy_a_pyarrow_table(db):
    # CN_TEST(u_py_arrow_copy)
    table = pa.table(
        {
            "id": pa.array([1, 2, 3], pa.int64()),
            "name": pa.array(["a", None, "c" * 5000], pa.large_string()),
            "small": pa.array([1, -2, 3], pa.int8()),
            "big": pa.array([1, 2, 2**32], pa.uint64()),
            "f": pa.array([0.5, None, -1.25], pa.float32()),
            "ok": pa.array([True, False, None]),
        }
    )
    with db.connect() as conn:
        assert copied(conn, table) == (3, 3, 0)
        rows = fetched(conn, "MATCH (p:P) RETURN p.id, p.name, p.small, p.big, p.f, p.ok ORDER BY p.id")
    assert rows == [(1, "a", 1, 1, 0.5, True), (2, None, -2, 2, None, False), (3, "c" * 5000, 3, 2**32, -1.25, None)]
    gc.collect()
    assert db.memory_stats()["result_bytes"] == 0


def run_ends(values, ends):
    return pa.RunEndEncodedArray.from_arrays(pa.array(ends, pa.int32()), pa.array(values))


def union(dense):
    types = pa.array([0, 1], pa.int8())
    if dense:
        return pa.UnionArray.from_dense(types, pa.array([0, 0], pa.int32()), [pa.array([5]), pa.array(["s"])])
    return pa.UnionArray.from_sparse(types, [pa.array([5, 0]), pa.array(["", "s"])])


utc = datetime.datetime(2024, 1, 2, 3, 4, 5, tzinfo=datetime.UTC)
# Each Arrow type that the reader takes, with the two values of the column as the engine reads them, in the query's
# terms.
TYPES = [
    (pa.array([True, None]), "true", None),
    (pa.array([-2, None], pa.int8()), "-2", None),
    (pa.array([2**63 - 1, None], pa.uint64()), str(2**63 - 1), None),
    (pa.array([0.5, None], pa.float32()), "0.5", None),
    (pa.array(["été", None], pa.large_string()), "'été'", None),
    (
        pa.array(["a string longer than twelve bytes", None], pa.string_view()),
        "'a string longer than twelve bytes'",
        None,
    ),
    (pa.array(["u", None, "u"]).dictionary_encode().slice(0, 2), "'u'", None),
    (run_ends(["r", None], [1, 2]), "'r'", None),
    (pa.array([19782, None], pa.date32()), "date('2024-02-29')", None),
    (pa.array([19782 * 86400000, None], pa.date64()), "date('2024-02-29')", None),
    (pa.array([43201, None], pa.time32("s")), "localtime('12:00:01')", None),
    (pa.array([43201000000000, None], pa.time64("ns")), "localtime('12:00:01')", None),
    (
        pa.array([datetime.datetime(2024, 1, 2, 3, 4, 5), None], pa.timestamp("us")),
        "localdatetime('2024-01-02T03:04:05')",
        None,
    ),
    (pa.array([utc, None], pa.timestamp("s", tz="+02:00")), "datetime('2024-01-02T05:04:05+02:00')", None),
    (pa.array([utc, None], pa.timestamp("ms", tz="Europe/Paris")), "datetime('2024-01-02T04:04:05+01:00')", None),
    (pa.array([1500, None], pa.duration("ms")), "duration({seconds: 1, nanoseconds: 500000000})", None),
    (
        pa.array([pa.scalar((1, 2, 3), pa.month_day_nano_interval()).as_py(), None], pa.month_day_nano_interval()),
        "duration({months: 1, days: 2, nanoseconds: 3})",
        None,
    ),
    (pa.array([decimal.Decimal("-123.45"), None], pa.decimal128(10, 2)), "$d", None),
    (pa.array([[1, 2], None]), "[1, 2]", None),
    (pa.array([[1, 3], []], pa.large_list(pa.int64())), "[1, 3]", "[]"),
    (pa.array([[1, 2], None], pa.list_view(pa.int64())), "[1, 2]", None),
    (pa.array([[1, 2], None], pa.list_(pa.int64(), 2)), "[1, 2]", None),
    (pa.array([[("b", 1), ("a", 2)], None], pa.map_(pa.string(), pa.int64())), "{a: 2, b: 1}", None),
    (pa.array([{"y": "s", "x": 1}, None]), "{x: 1, y: 's'}", None),
    (union(dense=True), "5", "'s'"),
    (union(dense=False), "5", "'s'"),
    (pa.nulls(2), None, None),
    (pa.array([-1, None], pa.timestamp("ns")), "localdatetime('1969-12-31T23:59:59.999999999')", None),
]


@engine_only
@pytest.mark.parametrize("array, first, second", TYPES, ids=[str(case[0].type).split("<")[0] for case in TYPES])
def test_copy_each_arrow_type(db, array, first, second):
    def same(expr):
        return "IS NULL" if expr is None else f"= {expr}"

    with db.connect() as conn:
        assert copied(conn, pa.table({"id": [1, 2], "v": array})) == (2, 2, 0)
        query = f"MATCH (a:P {{id: 1}}), (b:P {{id: 2}}) RETURN a.v {same(first)}, b.v {same(second)}"
        params = {"d": decimal.Decimal("-123.45")} if first == "$d" else None
        assert fetched(conn, query, params) == [(True, True)]


@engine_only
def test_copy_an_arrow_uuid_column(db):
    value = uuid.UUID(int=0x0123456789ABCDEF0123456789ABCDEF)
    column = pa.ExtensionArray.from_storage(pa.uuid(), pa.array([value.bytes], pa.binary(16)))
    with db.connect() as conn:
        assert copied(conn, pa.table({"id": [1], "u": column})) == (1, 1, 0)
        assert fetched(conn, "MATCH (p:P) RETURN p.u") == [(value,)]


@engine_only
def test_repeated_loads_stay_flat(db):
    # Each load gives back what it held: the statement memory after 200 loads is what it was after the first.
    def table(load):
        ids = range(load * 100, load * 100 + 100)
        return pa.table({"id": pa.array(ids, pa.int64()), "s": [f"v{i}" for i in ids]})

    with db.connect() as conn:
        assert copied(conn, table(0)) == (100, 100, 0)
        first = db.memory_stats()["statement_bytes"]
        for load in range(1, 201):
            assert copied(conn, table(load)) == (100, 100, 0)
        assert db.memory_stats()["statement_bytes"] == first


@engine_only
@pytest.mark.parametrize("codec", ["none", "snappy", "gzip"])
def test_parquet_export_reads_in_pyarrow(db, codec):
    # Every column class, a column of only nulls and a result with no rows, as pyarrow reads the file.
    value = uuid.UUID(int=0x0123456789ABCDEF0123456789ABCDEF)
    query = (
        "UNWIND [1, 2] AS i RETURN 's' + toString(i) AS s, $b AS b, $u AS u, date('2024-02-29') AS d, "
        "localtime('12:00:01.5') AS lt, time('12:00:01Z') AS t, localdatetime('1600-01-01T00:00') AS ldt, "
        "datetime('2024-01-02T03:04:05Z') AS dt, CASE i WHEN 1 THEN $d1 ELSE $d2 END AS dec, null AS n"
    )
    params = {"b": b"\x00\x01", "u": value, "d1": decimal.Decimal("1.5"), "d2": decimal.Decimal("2.25")}
    row = {
        "s": "s1",
        "b": b"\x00\x01",
        "u": value,
        "d": datetime.date(2024, 2, 29),
        "lt": datetime.time(12, 0, 1, 500000),
        "t": datetime.time(12, 0, 1),
        "ldt": datetime.datetime(1600, 1, 1),
        "dt": datetime.datetime(2024, 1, 2, 3, 4, 5, tzinfo=datetime.UTC),
        "dec": decimal.Decimal("1.50"),
        "n": None,
    }
    cases = [
        (query, params, [row, {**row, "s": "s2", "dec": decimal.Decimal("2.25")}]),
        ("UNWIND [] AS i RETURN i", None, []),
    ]
    with db.connect() as conn:
        for text, bound, expected in cases:
            out = io.BytesIO()
            with conn.prepare(f"COPY ({text}) TO $out {{format: 'parquet', outer_codec: '{codec}'}}") as stmt:
                stmt.bind_sink("out", out)
                stmt.execute(bound).close()
            got = pq.read_table(io.BytesIO(out.getvalue())).to_pylist()
            # pyarrow gives a UUID column as uuid.UUID or as its 16 bytes, depending on the version.
            for cells in got:
                if isinstance(cells.get("u"), bytes):
                    cells["u"] = uuid.UUID(bytes=cells["u"])
            assert got == expected


@engine_only
def test_copy_in_batches(db):
    # Many arrays, each cut to its slice: rows are read in stream order, and none is read twice.
    n = 100_000
    table = pa.table({"id": pa.array(range(n), pa.int64()), "s": [f"v{i}" for i in range(n)]})
    with db.connect() as conn:
        assert copied(conn, pa.Table.from_batches(table.slice(10, 50_000).to_batches(max_chunksize=777))) == (
            50_000,
            50_000,
            0,
        )
        assert fetched(conn, "MATCH (p:P) RETURN count(p), min(p.id), max(p.id)") == [(50_000, 10, 50_009)]
        assert fetched(conn, "MATCH (p:P {id: 777}) RETURN p.s") == [("v777",)]
        assert copied(conn, table.slice(0, 0)) == (0, 0, 0)


@engine_only
def test_a_value_the_engine_cannot_hold(db):
    # A uint64 above the integer range is a row error. It stops the COPY or, under skip, goes to the rejects.
    table = pa.table({"id": [1, 2, 3], "v": pa.array([1, 2**63, 3], pa.uint64())})
    with db.connect() as conn:
        with pytest.raises(cn.Error, match="source #0:2:2: a uint64 value above the integer range"):
            copied(conn, table)
        assert copied(conn, table, ", on_error: 'skip'") == (3, 2, 1)
        assert fetched(conn, "MATCH (p:P) RETURN p.id ORDER BY p.id") == [(1,), (3,)]


@pytest.mark.parametrize(
    "column, message",
    [
        (pa.array([1], pa.timestamp("s", tz="Mars/Base")), "unknown time zone 'Mars/Base'"),
        (pa.array([[("a", 1), ("a", 2)]], pa.map_(pa.string(), pa.int64())), "a map with key 'a' twice"),
        (pa.array([[(1, 2)]], pa.map_(pa.int64(), pa.int64())), "a map key of Arrow type 'l'"),
    ],
)
@engine_only
def test_a_stream_the_engine_refuses(db, column, message):
    with db.connect() as conn:
        with pytest.raises(cn.Error, match=message):
            copied(conn, pa.table({"id": [1], "v": column}))
        assert fetched(conn, "MATCH (p:P) RETURN count(p)") == [(0,)]


@engine_only
def test_the_stream_names_the_columns(db):
    table = pa.table({"id": [1]})
    with db.connect() as conn:
        for options in (", columns: ['id']", ", types: {id: 'INTEGER'}"):
            with pytest.raises(cn.Error):
                copied(conn, table, options)
        with conn.prepare("COPY P FROM $rows {key: 'id', header: true}") as stmt:
            stmt.bind_arrow("rows", table)
            with pytest.raises(cn.Error, match="takes format 'arrow_c'"):
                stmt.execute()
        with conn.prepare("COPY P FROM $rows {format: 'arrow_c', key: 'id'}") as stmt:
            stmt.bind_source("rows", io.BytesIO(b"id\n1\n"))
            with pytest.raises(cn.Error, match="reads only a source bound with cn_bind_arrow_source"):
                stmt.execute()


@engine_only
def test_a_stream_is_read_once(db):
    with db.connect() as conn, conn.prepare("COPY P FROM $rows {format: 'arrow_c', key: 'id'}") as stmt:
        stmt.bind_arrow("rows", pa.table({"id": [1, 2]}))
        with stmt.execute() as result:
            assert result.fetchall()[0][:2] == (2, 2)
        with pytest.raises(cn.Error, match="read by an earlier execution"):
            stmt.execute()
        stmt.bind_arrow("rows", pa.table({"id": [3]}))
        with stmt.execute() as result:
            assert result.fetchall()[0][:2] == (1, 1)
        # A stream that is bound but never executed is released along with the statement.
        stmt.bind_arrow("rows", pa.table({"id": [4]}))


@engine_only
def test_a_reader_that_fails_midway(db):
    schema = pa.schema([("id", pa.int64())])

    def batches():
        yield pa.record_batch([pa.array([1, 2])], schema=schema)
        raise ValueError("the producer lost its file")

    with db.connect() as conn:
        with pytest.raises(cn.Error, match="the producer lost its file"):
            copied(conn, pa.RecordBatchReader.from_batches(schema, batches()))
        assert fetched(conn, "MATCH (p:P) RETURN count(p)") == [(0,)]


@engine_only
def test_a_key_the_graph_holds(db):
    with db.connect() as conn:
        assert copied(conn, pa.table({"id": [1]})) == (1, 1, 0)
        with pytest.raises(cn.Error, match="row 1 of source 0: the key already exists in the graph"):
            copied(conn, pa.table({"id": [1]}))


@engine_only
def test_a_long_decimal_both_ways(db):
    # 400 digits: exported as text and read back by the COPY as the same decimal.
    value = decimal.Decimal("-" + "7" * 390 + "." + "1" * 10)
    with db.connect() as conn:
        with conn.execute("RETURN 1 AS id, $d AS v", {"d": value}) as result:
            table = pa.table(result)
        assert table.column("v").to_pylist() == [str(value)]
        assert copied(conn, table) == (1, 1, 0)
        assert fetched(conn, "MATCH (p:P) RETURN p.v = $d", {"d": value}) == [(True,)]
