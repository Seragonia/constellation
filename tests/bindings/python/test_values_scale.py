"""Values past the memory limit, read through the batch API and through Arrow: a result read by pyarrow in
another process, a map key of 64 MiB, and a 100 MiB string column read by pyarrow."""

import datetime as dt
import decimal
import io
import pickle
import string
import subprocess
import sys

import constellation as cn
import pyarrow as pa
import pytest

# The test stub runs none of these statements; they run on the engine only.
engine_only = pytest.mark.skipif(cn.version().startswith("constellation-stub"), reason="needs the engine")

MIB = 1 << 20
KEY_BYTES = 64 * MIB
STRING_BYTES = 100 * MIB
ALPHABET = string.ascii_lowercase

SCALARS = [
    [1, -(2**63), 2**63 - 1, None],
    [1.5, -0.0, None],
    [True, False, None],
    ["été", "", None],
    [b"\x00\xff", b"", None],
    [decimal.Decimal("-12.340"), decimal.Decimal("0"), None],
    [dt.date(2024, 2, 29), dt.date(1, 1, 1), None],
    [dt.datetime(2024, 1, 2, 3, 4, 5, 6), None],
]
LISTS = [[[1, 2], [], None]]
MAPS = [[{"a": 1, "b": None}, {}, None]]

# The result is read in another process: pyarrow reads the IPC file that the parent wrote and prints the values of the
# column.
CHILD = """
import decimal, pickle, sys
import pyarrow as pa

table = pa.ipc.open_file(sys.argv[1]).read_all()
column = table.column(0)
values = column.to_pylist()
if pa.types.is_map(column.type):
    values = [None if item is None else dict(item) for item in values]
# A decimal column is text tagged cn:type=decimal.
if (table.schema.field(0).metadata or {}).get(b"cn:type") == b"decimal":
    values = [None if item is None else decimal.Decimal(item) for item in values]
sys.stdout.buffer.write(pickle.dumps(values))
"""


@pytest.fixture
def conn():
    with cn.open() as db, db.connect() as c:
        yield c


@engine_only
@pytest.mark.parametrize("rows", SCALARS + LISTS + MAPS)
def test_arrow_read_in_another_process(conn, rows, tmp_path):
    # CN_TEST(x_api_arrow_independent)
    query = "UNWIND $rows AS v RETURN v"
    with conn.execute(query, {"rows": rows}) as result:
        expected = [row[0] for row in result.fetchall()]
    ipc = tmp_path / "rows.arrow"
    with conn.execute(query, {"rows": rows}) as result:
        reader = pa.RecordBatchReader.from_stream(result)
        with pa.OSFile(str(ipc), "wb") as sink, pa.ipc.new_file(sink, reader.schema) as writer:
            for batch in reader:
                writer.write_batch(batch)
    done = subprocess.run([sys.executable, "-c", CHILD, str(ipc)], capture_output=True, check=True)
    assert pickle.loads(done.stdout) == expected


@engine_only
def test_map_key_of_64_mib():
    # CN_TEST(s_api_large_map_key)
    key = (ALPHABET * (KEY_BYTES // len(ALPHABET) + 1)).encode()[:KEY_BYTES]
    with cn.open(memory_limit=32 * MIB) as db, db.connect() as conn:
        # A map is not a property value in openCypher: the map goes out and back as a parameter.
        with conn.prepare("RETURN $m AS m") as stmt:
            with stmt.bind_writer("m") as w:
                w.begin_map().key_stream(io.BytesIO(key), chunk=MIB).scalar(1).end()
            with stmt.execute() as result, next(result) as batch, batch.reader(0, 0) as reader:
                events = iter(reader)
                assert next(events)[0] == cn.MAP_BEGIN
                event, large = next(events)
                assert event == cn.MAP_KEY and isinstance(large, cn.LargeValue)
                with large.open() as f:
                    assert f.read() == key
                assert [event for event, _ in events] == [cn.SCALAR, cn.MAP_END, cn.END]


@engine_only
def test_pyarrow_reads_a_100_mib_string_column():
    # CN_TEST(s_api_arrow_host_alloc)
    big = (ALPHABET * (STRING_BYTES // len(ALPHABET) + 1))[:STRING_BYTES]
    query = "UNWIND [1, 2, 3] AS i RETURN CASE WHEN i = 2 THEN $s ELSE 'x' END AS s"
    with cn.open(memory_limit=32 * MIB) as db, db.connect() as conn:
        with conn.execute(query, {"s": big}) as result, next(result) as batch:
            expected = [batch.value(0, row, max_bytes=STRING_BYTES) for row in range(len(batch))]
        with conn.execute(query, {"s": big}) as result:
            result.arrow_large_values = cn.ARROW_HOST
            # Each array goes back as soon as it is read, because holding them all would exceed the result's credit.
            column = [v for batch in pa.RecordBatchReader.from_stream(result) for v in batch.column("s").to_pylist()]
    assert expected == ["x", big, "x"]
    assert column == expected
