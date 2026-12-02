"""The PyCapsule stream: pyarrow reads a result without copies through Python, and every byte is given back."""

import gc

import constellation as cn
import pyarrow as pa
import pytest


@pytest.fixture
def db():
    with cn.open() as database:
        yield database


def test_pyarrow_reads_a_result(db):
    # CN_TEST(u_py_capsule)
    with db.connect() as conn, conn.execute("UNWIND range(1, 3000) AS i RETURN i") as result:
        table = pa.RecordBatchReader.from_stream(result).read_all()
        assert table.column_names == ["i"]
        assert table.num_rows == 3000
        assert table.column(0).to_pylist()[-1] == 3000
        assert db.memory_stats()["result_bytes"] > 0
        del table
    gc.collect()
    assert db.memory_stats()["result_bytes"] == 0


@pytest.mark.parametrize("large_values", [cn.ARROW_REFERENCE, cn.ARROW_HOST])
def test_strings_through_either_allocator(db, large_values):
    with db.connect() as conn, conn.execute("RETURN $a, $b", {"a": "été", "b": 7}) as result:
        result.arrow_large_values = large_values
        table = pa.table(result)
        assert table.to_pylist() == [{"a": "été", "b": 7}]
        del table
    gc.collect()
    assert db.memory_stats()["result_bytes"] == 0


def test_unsupported_column_refused(db):
    with db.connect() as conn, conn.execute("RETURN $a", {"a": 1.5}) as result, pytest.raises(cn.Error) as raised:
        pa.table(result)
    assert raised.value.code == cn.ERR_ARROW_SCHEMA


def test_capsule_dropped_unread(db):
    with db.connect() as conn, conn.execute("UNWIND range(1, 10) AS i RETURN i") as result:
        capsule = result.__arrow_c_stream__()
        assert db.memory_stats()["result_bytes"] > 0
        del capsule
    assert db.memory_stats()["result_bytes"] == 0
