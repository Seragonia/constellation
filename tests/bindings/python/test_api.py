"""The Python binding against the engine's C API: values both ways, errors, results, large values, transactions."""

import datetime as dt
import decimal
import io
import uuid

import constellation as cn
import pytest


@pytest.fixture
def conn():
    with cn.open() as db, db.connect() as c:
        yield c


def echo(conn, value):
    with conn.execute("RETURN $a", {"a": value}) as result:
        return result.fetchall()[0][0]


@pytest.mark.parametrize(
    "value",
    [
        None,
        True,
        -(2**63),
        2**63 - 1,
        2**80,
        1.5,
        "",
        "été",
        b"\x00\xff",
        decimal.Decimal("-12.340"),
        decimal.Decimal("0"),
        dt.date(2024, 2, 29),
        dt.time(23, 59, 59, 999_999),
        dt.time(1, 2, tzinfo=dt.timezone(dt.timedelta(hours=-5))),
        dt.datetime(1, 1, 1),
        dt.datetime(2024, 3, 31, 2, 30, tzinfo=dt.timezone(dt.timedelta(hours=2))),
        uuid.UUID(int=0x0123456789ABCDEF0123456789ABCDEF),
        cn.Duration(14, -3, 7, 500),
        cn.Vector.of([1.0, -2.5]),
        cn.Node(1, 42),
        cn.Relationship(1, 7, 42, 43),
        cn.RdfTerm(3, "chat", "", "fr"),
        cn.Temporal(cn._values.DATE, -800_000, 0),
        [1, "two", [3.0, None], {"k": b"v"}],
        {"outer": {"inner": [True]}, "": 0},
    ],
)
def test_values_round_trip(conn, value):
    # CN_TEST(x_api_roundtrip)
    assert echo(conn, value) == value


def test_zoned_datetime_keeps_zone(conn):
    zoneinfo = pytest.importorskip("zoneinfo")
    try:
        paris = zoneinfo.ZoneInfo("Europe/Paris")
    except zoneinfo.ZoneInfoNotFoundError:
        pytest.skip("no time zone database")
    value = dt.datetime(2024, 10, 27, 2, 30, fold=1, tzinfo=paris)
    out = echo(conn, value)
    assert out == value
    assert out.utcoffset() == value.utcoffset()


def test_nanoseconds_are_not_rounded(conn):
    value = cn.Temporal(cn._values.LOCAL_TIME, 0, 1)
    assert echo(conn, value) == value


def test_vector_values(conn):
    assert echo(conn, cn.Vector.of([1, -2], element=4)).tolist() == [1, -2]


def test_large_values(conn):
    text = "x" * 5000 + "é"
    assert echo(conn, text) == text
    stmt = conn.prepare("RETURN $a")
    stmt.bind_stream("a", io.BytesIO(b"\x01" * 3000), cn._values.BYTES, chunk=1000)
    with stmt, stmt.execute() as result, next(result) as batch:
        with pytest.raises(cn.ValueTooLargeError):
            batch.value(0, 0, max_bytes=100)
        assert batch.value(0, 0) == b"\x01" * 3000
        with batch.open(0, 0) as f:
            f.seek(2990)
            assert f.read() == b"\x01" * 10
            assert f.size() == 3000


def test_large_value_inside_a_list(conn):
    big = "y" * 2000
    assert echo(conn, ["a", big]) == ["a", big]
    with conn.execute("RETURN $a", {"a": [big]}) as result, next(result) as batch:
        with pytest.raises(cn.ValueTooLargeError):
            batch.value(0, 0, max_bytes=10)
        with batch.reader(0, 0) as reader:
            events = list(reader)
        assert [e for e, _ in events] == [cn.LIST_BEGIN, cn.LARGE_SCALAR, cn.LIST_END, cn.END]


def test_writer_keys_and_streams(conn):
    stmt = conn.prepare("RETURN $m")
    with stmt, stmt.bind_writer("m") as w:
        w.begin_map().key_stream(io.BytesIO("clé".encode()), chunk=1).scalar(decimal.Decimal("1.5"))
        w.key("n").begin_list().end().end().end()
        with stmt.execute() as result:
            assert result.fetchall() == [({"clé": decimal.Decimal("1.5"), "n": []},)]


def test_writer_refuses_bad_keys(conn):
    stmt = conn.prepare("RETURN $m")
    with stmt, stmt.bind_writer("m") as w, pytest.raises(TypeError):
        w.value({1: 2})


def test_unknown_python_type(conn):
    with pytest.raises(TypeError):
        echo(conn, object())


def test_bind_text(conn):
    with conn.prepare("RETURN $a, $b") as stmt:
        assert stmt.param_names() == ["a", "b"]
        stmt.bind_text("a", cn._values.INT64, "-17")
        stmt.bind_text("b", cn._values.STRING, "17")
        with stmt.execute() as result:
            assert result.columns == ["a", "b"]
            assert result.fetchall() == [(-17, "17")]
        with pytest.raises(cn.Error) as raised:
            stmt.bind_text("a", cn._values.INT64, "x")
        assert raised.value.code == cn.ERR_ARGUMENT


def test_syntax_error_fields(conn):
    # CN_TEST(x_api_scenarios)
    with pytest.raises(cn.Error) as raised:
        conn.prepare("RETRUN 1")
    error = raised.value
    assert (error.code, error.phase, error.position, error.kind) == (cn.ERR_SYNTAX, 1, 0, 1)
    assert error.name == "RETRUN"
    assert error.suggestions == ("RETURN", "UNWIND")
    assert error.language_code == "42001"
    assert str(error).startswith("CN_ERR_SYNTAX: ")
    assert not error.retryable


def test_unbound_parameter(conn):
    with pytest.raises(cn.Error) as raised, conn.prepare("RETURN $missing") as stmt:
        stmt.execute()
    assert raised.value.code == cn.ERR_SEMANTIC
    assert raised.value.name == "missing"


def test_range_batches_and_credit(conn):
    with conn.execute("UNWIND range(1, 2500) AS i RETURN i") as result:
        assert result.column_types == [cn._values.INT64]
        first, second = next(result), next(result)
        with pytest.raises(cn.Error) as raised:
            result.next_batch()
        assert raised.value.code == cn.ERR_RESULT_CREDIT
        assert first.column(0)[:3] == [1, 2, 3]
        assert len(second) == 1024
        first.release()
        second.release()
        rest = list(result)
        assert [len(b) for b in rest] == [452]
        assert result.summary()["rows"] == 2500


def test_fetch_limits(conn):
    with conn.execute("UNWIND range(1, 3000) AS i RETURN i") as result:
        assert [r[0] for r in result.fetchmany(1030)] == list(range(1, 1031))
        assert result.fetchmany(5) == [(i,) for i in range(1031, 1036)]
        with pytest.raises(cn.ValueTooLargeError):
            result.fetchall(max_rows=100)
    with conn.execute("UNWIND range(1, 3000) AS i RETURN i") as result:
        assert len(result.fetchall()) == 3000


def test_batch_outlives_result(conn):
    stmt = conn.prepare("RETURN $a")
    stmt.bind("a", "kept")
    result = stmt.execute()
    batch = result.next_batch()
    result.close()
    stmt.close()
    assert batch.value(0, 0) == "kept"
    batch.release()
    assert batch.closed
    with pytest.raises(cn.Error) as raised:
        batch.value(0, 0)
    assert raised.value.code == cn.ERR_HANDLE_CLOSED


def test_execute_result_owns_statement(conn):
    result = conn.execute("RETURN $a", {"a": 1})
    statement = result.parent
    result.close()
    assert statement.closed


def test_close_order_and_twice():
    db = cn.open()
    conn = db.connect()
    stmt = conn.prepare("RETURN $a")
    db.close()
    db.close()
    stmt.close()
    conn.close()
    with pytest.raises(cn.Error) as raised:
        conn.prepare("RETURN 1")
    assert raised.value.code == cn.ERR_HANDLE_CLOSED


def test_elements(conn):
    node = cn.Node(1, 9)
    with conn.execute("RETURN $n", {"n": node}) as result, next(result) as batch:
        assert batch.value(0, 0) == node
        assert batch.labels(node) == ["Person"]
        assert batch.properties(node) == {"id": 9}
        assert batch.property(node, "id") == 9
        assert batch.property(node, "missing") is None
        assert batch.labels(cn.Relationship(1, 2, 3, 4)) == ["KNOWS"]


def test_transactions(conn):
    conn.begin()
    token = conn.txn_token()
    assert len(token) == 32
    assert conn.commit() > 0
    conn.begin()
    conn.prepare("RETURN $a /* stub:commit_unknown */").close()
    with pytest.raises(cn.Error) as raised:
        conn.commit()
    assert raised.value.code == cn.COMMIT_UNKNOWN
    assert raised.value.token is not None
    assert conn.parent.commit_outcome(raised.value.token) == (1, 77)
    conn.begin(read_only=True)
    conn.rollback()


def test_templates_and_catalog():
    with cn.open() as db, db.connect() as conn:
        db.add_template("echo", "RETURN $a")
        with conn.template("echo") as stmt:
            stmt.bind("a", 5)
            with stmt.execute() as result:
                assert result.fetchall() == [(5,)]
        with conn.templates() as result:
            assert result.fetchall() == [("echo", "opencypher", "RETURN $a")]
        with conn.grammar() as result:
            assert result.columns == ["kind", "name", "text"]
            assert ("keyword", "RETURN", "") in result.fetchall()
        with conn.check() as result:
            assert result.fetchall() == []
        conn.restrict(cn.CONN_TEMPLATES_ONLY)


def test_database_reports():
    with cn.open(memory_limit=64 << 20) as db:
        assert db.memory_stats()["limit"] == 64 << 20
        assert db.health()["halted"] == 0
        assert db.recovery_info()["batches"] == 0
        events, lost = db.read_events()
        assert events[0][4] == 7
        assert lost == 0
        db.grant(".", read=True)
        db.revoke_all()
        with pytest.raises(cn.Error):
            db.grant("")
        with db.connect() as conn:
            assert conn.progress()["state"] == 0
            assert db.open_handles()["connection"] >= 1
    with pytest.raises(cn.Error) as raised:
        cn.open(create=True, must_exist=True)
    assert raised.value.code == cn.ERR_ARGUMENT


def test_host_streams(conn):
    with conn.prepare("COPY x FROM $src") as stmt:
        stmt.bind_source("src", io.BytesIO(b"z" * 2500))
        with stmt.execute() as result:
            assert result.fetchall() == [(2500,)]
    sink = io.BytesIO()
    with conn.prepare("COPY (x) TO $out") as stmt:
        stmt.bind_sink("out", sink)
        with stmt.execute():
            pass
    assert sink.getvalue() == b"stub export\n" * 3


def test_host_stream_error_is_the_cause(conn):
    class Broken(io.RawIOBase):
        def read(self, n=-1):  # noqa: ARG002 - fails whatever is asked
            raise OSError("disk gone")

    with conn.prepare("COPY x FROM $src") as stmt:
        stmt.bind_source("src", Broken())
        with pytest.raises(cn.Error) as raised:
            stmt.execute()
    assert raised.value.code == cn.ERR_IO
    assert isinstance(raised.value.__cause__, OSError)


def test_explicit_options(conn):
    with conn.prepare("UNWIND range(1, 5000) AS i RETURN i") as stmt:
        stmt.set_option(cn.OPT_RESULT_CREDIT_BYTES, 4 << 16)
        stmt.set_option(cn.OPT_PRIORITY, 1)
        with pytest.raises(cn.Error):
            stmt.set_option(99, 0)


def test_version():
    assert cn.version()
    assert cn._c.abi_version() == cn._c.ABI
