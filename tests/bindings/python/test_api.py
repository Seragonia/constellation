"""The Python binding against the engine's C API: values both ways, errors, results, large values, transactions."""

import datetime as dt
import decimal
import io
import math
import os
import uuid
import weakref

import constellation as cn
import pytest

ON_STUB = cn.version().startswith("constellation-stub")
OUTCOME_COMMITTED, EVENT_STMT_END = 1, 1  # CN_OUTCOME_COMMITTED, CN_EVENT_STMT_END


@pytest.fixture
def conn():
    with cn.open() as db, db.connect() as c:
        yield c


def echo(conn, value):
    with conn.execute("RETURN $a", {"a": value}) as result:
        return result.fetchall()[0][0]


def days_from_civil(year, month, day):
    """Days from 1970-01-01 in the proleptic Gregorian calendar, for any year (dt.date stops at year 9999)."""
    year -= month <= 2
    era = year // 400
    year_of_era = year - era * 400
    day_of_year = (153 * (month + (-3 if month > 2 else 9)) + 2) // 5 + day - 1
    day_of_era = year_of_era * 365 + year_of_era // 4 - year_of_era // 100 + day_of_year
    return era * 146097 + day_of_era - 719468


def same_value(got, want):
    """Equal, with NaN equal to NaN and -0.0 kept apart from 0.0."""
    if isinstance(want, float):
        if math.isnan(want):
            return isinstance(got, float) and math.isnan(got)
        return isinstance(got, float) and got == want and math.copysign(1, got) == math.copysign(1, want)
    if isinstance(want, list):
        return isinstance(got, list) and len(got) == len(want) and all(map(same_value, got, want))
    if isinstance(want, dict):
        return isinstance(got, dict) and got.keys() == want.keys() and all(same_value(got[k], want[k]) for k in want)
    return got == want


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
        "a\x00b\U0001f600",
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
        cn.Temporal(cn._values.DATE, -800_000, 0),
        [1, "two", [3.0, None], {"k": b"v"}],
        {"outer": {"inner": [True]}, "": 0},
        -0.0,
        float("nan"),
        cn.Temporal(cn._values.DATE, days_from_civil(999_999_999, 1, 1), 0),
        cn.Temporal(cn._values.DATE, days_from_civil(-999_999_999, 12, 31), 0),
        decimal.Decimal("3" * 1_000_000),
        [None],
        {"n": None},
        [[[]], [{}, [{"x": [None]}]]],
        {"a": {"b": {"c": []}}},
    ],
)
def test_values_round_trip(conn, value):
    # CN_TEST(x_api_roundtrip)
    assert same_value(echo(conn, value), value)


@pytest.mark.skipif(ON_STUB, reason="needs the engine")
def test_decimal_aggregates(conn):
    xs = [decimal.Decimal("1.5"), decimal.Decimal("2.5")]
    with conn.execute("UNWIND $xs AS x RETURN sum(x), avg(x)", {"xs": xs}) as result:
        assert result.fetchall() == [(decimal.Decimal("4.0"), 2.0)]


def test_timedelta_binds_as_a_duration(conn):
    assert echo(conn, dt.timedelta(days=-1, seconds=5, microseconds=7)) == cn.Duration(0, -1, 5, 7000)
    assert echo(conn, [dt.timedelta(0)]) == [cn.Duration(0, 0, 0, 0)]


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
        w.key("n").begin_list().end().end()
        with stmt.execute() as result:
            assert result.fetchall() == [({"clé": decimal.Decimal("1.5"), "n": []},)]


def test_writer_refuses_bad_keys(conn):
    stmt = conn.prepare("RETURN $m")
    with stmt, stmt.bind_writer("m") as w, pytest.raises(TypeError):
        w.value({1: 2})


def test_lone_surrogate_refused(conn):
    with pytest.raises(UnicodeEncodeError):
        echo(conn, "a\ud800")
    with pytest.raises(UnicodeEncodeError):
        echo(conn, ["a\ud800"])


def test_unknown_python_type(conn):
    with pytest.raises(TypeError):
        echo(conn, object())


def test_bind_text(conn):
    with conn.prepare("RETURN $a, $b") as stmt:
        assert stmt.param_names() == ["a", "b"]
        stmt.bind_text("a", cn._values.INT64, "-17")
        stmt.bind_text("b", cn._values.STRING, "17")
        with stmt.execute() as result:
            assert result.columns == ["$a", "$b"]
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
    assert error.suggestions == ("RETURN",)
    assert error.language_code == "SyntaxError.UnexpectedSyntax"
    assert str(error).startswith("CN_ERR_SYNTAX: ")
    assert not error.retryable


@pytest.mark.skipif(ON_STUB, reason="the stub has no write conflicts")
def test_conflict_is_retryable():
    with cn.open() as db, db.connect() as one, db.connect() as two:
        one.execute("CREATE CONSTRAINT u_v FOR (n:U) REQUIRE n.v IS UNIQUE").close()
        one.begin()
        two.begin()
        one.execute("CREATE (:U {v: 6})").close()
        with pytest.raises(cn.Error) as raised:
            two.execute("CREATE (:U {v: 6})").close()
        assert raised.value.code == cn.ERR_CONFLICT
        assert raised.value.retryable
        two.rollback()
        one.rollback()


def test_unbound_parameter(conn):
    with pytest.raises(cn.Error) as raised, conn.prepare("RETURN $missing") as stmt:
        stmt.execute()
    assert raised.value.code == cn.ERR_SEMANTIC
    assert raised.value.name == "missing"


def test_range_batches_and_credit(conn):
    with conn.execute("UNWIND range(1, 2500) AS i RETURN i") as result:
        # A declared type is either the type of the values or ANY (11-values-api.md).
        assert result.column_types[0] in (cn._values.INT64, 0)
        first, second = next(result), next(result)
        with pytest.raises(cn.Error) as raised:
            result.next_batch()
        assert raised.value.code == cn.ERR_RESULT_CREDIT
        assert first.column(0)[:3] == [1, 2, 3]
        sizes = [len(first), len(second)]
        first.release()
        second.release()
        sizes += [len(b) for b in result]
        assert all(0 < n <= 1024 for n in sizes)
        assert sum(sizes) == 2500
        assert result.summary()["rows"] == 2500


def test_fetch_limits(conn):
    with conn.execute("UNWIND range(1, 3000) AS i RETURN i") as result:
        assert [r[0] for r in result.fetchmany(1030)] == list(range(1, 1031))
        assert result.fetchmany(5) == [(i,) for i in range(1031, 1036)]
        with pytest.raises(cn.ValueTooLargeError):
            result.fetchall(max_rows=100)
    with conn.execute("UNWIND range(1, 3000) AS i RETURN i") as result:
        assert len(result.fetchall()) == 3000


def test_fetchmany_then_batches(conn):
    # CN_TEST(u_py_fetch_then_batch)
    query = "UNWIND range(1, 10000) AS i RETURN i"
    with conn.execute(query) as result, result.next_batch() as batch:
        first = len(batch)
    assert first < 10000
    with conn.execute(query) as result:
        assert result.fetchmany(1) == [(1,)]
        for call in (result.next_batch, lambda: next(iter(result)), result.__arrow_c_stream__):
            with pytest.raises(cn.Error) as raised:
                call()
            assert raised.value.code == cn.ERR_MISUSE
        # At the batch's end nothing is left over, and the batches go on from the next row.
        assert result.fetchmany(first - 1) == [(i,) for i in range(2, first + 1)]
        with result.next_batch() as batch:
            assert batch.fetch()[0] == (first + 1,)
        assert result.fetchall()[-1] == (10000,)
    with conn.execute("UNWIND range(1, 3) AS i RETURN i") as result:
        assert result.fetchmany(1) == [(1,)]
        with pytest.raises(cn.Error):
            result.next_batch()
        assert result.fetchall() == [(2,), (3,)]
        assert result.next_batch() is None


@pytest.mark.skipif(ON_STUB, reason="the stub names no column after its alias")
def test_long_column_names(conn):
    # CN_TEST(u_py_long_column_name)
    for name in ("a" * 1024, "a" * 1025, "a" * 1023 + "é" + "a" * 100, "é" * 40_000):
        with conn.execute(f"RETURN 7 AS {name}") as result:
            assert result.columns == [name]
            assert result.fetchall() == [(7,)]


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


def test_database_closed_under_live_children():
    db = cn.open()
    conn = db.connect()
    result = conn.execute("UNWIND range(1, 3000) AS i RETURN i")
    big = "z" * 5000
    with conn.execute("RETURN $a", {"a": big}) as small, next(small) as batch:
        lob = batch.open(0, 0)
    db.close()
    conn.close()
    if ON_STUB:
        assert lob.read() == big.encode()
        assert sum(len(b) for b in result) == 3000
        assert result.next_batch() is None
    else:
        # The engine closes a database's descendants with it.
        for call in (lob.read, result.next_batch):
            with pytest.raises(cn.Error) as raised:
                call()
            assert raised.value.code == cn.ERR_HANDLE_CLOSED
    lob.close()
    result.close()
    with pytest.raises(cn.Error) as raised:
        result.next_batch()
    assert raised.value.code == cn.ERR_HANDLE_CLOSED


def test_close_order_and_twice(tmp_path):
    path = tmp_path / "close.db"
    db = cn.open(str(path), flags=cn.OPEN_ALLOW_UNVERIFIED_FS)
    conn = db.connect()
    stmt = conn.prepare("RETURN $a")
    db.close()
    if not ON_STUB:
        os.remove(path)
    db.close()
    stmt.close()
    conn.close()
    with pytest.raises(cn.Error) as raised:
        conn.prepare("RETURN 1")
    assert raised.value.code == cn.ERR_HANDLE_CLOSED


@pytest.mark.parametrize("value", [cn.Node(1, 42), cn.Relationship(1, 7, 42, 43)])
def test_elements_are_not_parameters(conn, value):
    # 20-c-api.md: a node and a relationship are refused at the bind.
    with pytest.raises(cn.Error) as raised:
        echo(conn, value)
    assert raised.value.code == cn.ERR_UNSUPPORTED
    with pytest.raises(cn.Error) as raised:
        echo(conn, [value])
    assert raised.value.code == cn.ERR_UNSUPPORTED


def test_literal_parameter(conn):
    # 20-c-api.md: an RDF literal binds both alone and inside a list.
    back = echo(conn, cn.RdfTerm(3, "chat", "", "fr"))
    assert (back.kind, back.lexical, back.language) == (3, "chat", "fr")
    [item] = echo(conn, [cn.RdfTerm(3, "chat", "", "fr")])
    assert (item.kind, item.lexical, item.language) == (3, "chat", "fr")


def test_transactions(conn):
    conn.begin()
    with pytest.raises(cn.Error) as raised:
        conn.txn_token()
    assert raised.value.code == cn.ERR_MISUSE
    conn.execute("CREATE ()").close()
    token = conn.txn_token()
    assert len(token) == 32
    csn = conn.commit()
    assert csn > 0
    assert conn.parent.commit_outcome(token) == (OUTCOME_COMMITTED, csn)
    conn.begin()
    assert conn.commit() == 0
    conn.begin(read_only=True)
    conn.rollback()


@pytest.mark.skipif(not ON_STUB, reason="the engine cannot be made to lose a commit's outcome")
def test_commit_unknown(conn):
    conn.begin()
    conn.prepare("RETURN $a /* stub:commit_unknown */").close()
    with pytest.raises(cn.Error) as raised:
        conn.commit()
    assert raised.value.code == cn.COMMIT_UNKNOWN
    assert raised.value.token is not None
    assert conn.parent.commit_outcome(raised.value.token) == (OUTCOME_COMMITTED, 77)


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
            assert ("property", "@id", "`@id`") in result.fetchall()
        with conn.grammar(cn.SPARQL) as result:
            assert any(kind == "production" for kind, _, _ in result.fetchall())
        with conn.check() as result:
            assert result.fetchall() == []
        conn.restrict(cn.CONN_TEMPLATES_ONLY)


def test_database_reports():
    with cn.open(memory_limit=64 << 20) as db:
        assert db.memory_stats()["limit"] == 64 << 20
        assert db.health()["halted"] == 0
        assert db.recovery_info()["batches"] == 0
        db.grant(".", read=True)
        db.revoke_all()
        with pytest.raises(cn.Error):
            db.grant("")
        with db.connect() as conn:
            with conn.execute("RETURN $a", {"a": 1}) as result:
                assert result.fetchall() == [(1,)]
            events, lost = db.read_events()
            assert EVENT_STMT_END in [event[1] for event in events]
            assert lost == 0
            assert conn.progress()["state"] == 0
            assert db.open_handles()["connection"] >= 1
    with pytest.raises(cn.Error) as raised:
        cn.open(create=True, must_exist=True)
    assert raised.value.code == cn.ERR_ARGUMENT


def test_host_streams(conn):
    lines = b"id\n" + b"".join(b"%d\n" % i for i in range(1, 2501))
    with conn.prepare("COPY P FROM $src {key: 'id', header: true}") as stmt:
        stmt.bind_source("src", io.BytesIO(lines))
        with stmt.execute() as result:
            assert result.columns[:2] == ["rows_read", "nodes_loaded"]
            assert result.fetchall()[0][:2] == (2500, 2500)


@pytest.mark.skipif(not ON_STUB, reason="the stub's own statement; test_engine exports a query")
def test_host_sink(conn):
    sink = io.BytesIO()
    with conn.prepare("COPY (x) TO $out") as stmt:
        stmt.bind_sink("out", sink)
        with stmt.execute():
            pass
    assert sink.getvalue() == b"stub export\n" * 3


def test_a_stream_bound_again_frees_the_one_before(conn):
    # CN_TEST(u_py_stream_rebound)
    streams = [io.BytesIO(b"id\n%d\n" % i) for i in range(3)]
    alive = [weakref.ref(s) for s in streams]
    with conn.prepare("COPY P FROM $src {key: 'id', header: true}") as stmt:
        stmt.bind_source("src", streams.pop(0))
        stmt.bind_source("src", streams.pop(0))
        assert alive[0]() is None
        result = stmt.execute()
        stmt.bind_source("src", streams.pop(0))
        assert alive[1]() is not None  # the open result may still read it
        result.close()
        del result
        assert alive[1]() is None
        stmt.execute().close()
    with pytest.raises(cn.Error):
        stmt.bind_source("src", io.BytesIO())


def test_host_stream_error_is_the_cause(conn):
    class Broken(io.RawIOBase):
        def read(self, n=-1):  # noqa: ARG002 - fails whatever is asked
            raise OSError("disk gone")

    with conn.prepare("COPY P FROM $src {key: 'id', header: true}") as stmt:
        stmt.bind_source("src", Broken())
        with pytest.raises(cn.Error) as raised:
            stmt.execute()
    assert raised.value.code == cn.ERR_IO
    assert isinstance(raised.value.__cause__, OSError)


def test_explicit_options(conn):
    with conn.prepare("UNWIND range(1, 5000) AS i RETURN i") as stmt:
        stmt.set_option(cn.OPT_RESULT_CREDIT_BYTES, 4 << 16)
        stmt.set_option(cn.OPT_PRIORITY, 10)
        with pytest.raises(cn.Error) as raised:
            stmt.set_option(cn.OPT_PRIORITY, 1)
        assert raised.value.code == cn.ERR_ARGUMENT
        with pytest.raises(cn.Error):
            stmt.set_option(99, 0)
        with pytest.raises(cn.Error) as raised:
            stmt.set_option(cn.OPT_GRAPHQL_OPERATION, "A")
        assert raised.value.code == cn.ERR_ARGUMENT


@pytest.mark.skipif(ON_STUB, reason="the stub runs no GraphQL")
def test_graphql_operation(conn):
    with conn.prepare('type Person @node(label: "Person") { id: ID! @id name: String }', cn.GRAPHQL) as stmt:
        stmt.execute().close()
    document = "query One { __typename } query Two { again: __typename }"
    with conn.prepare(document, cn.GRAPHQL) as stmt:
        with pytest.raises(cn.Error) as raised:
            stmt.execute()
        assert "name the one to run" in str(raised.value)
        for name, key in (("One", "__typename"), ("Two", "again")):
            stmt.set_option(cn.OPT_GRAPHQL_OPERATION, name)
            with stmt.execute() as result:
                assert result.fetchall() == [('{"data":{"%s":"Query"}}' % key,)]


def test_version():
    assert cn.version()
    assert cn._c.abi_version() == cn._c.ABI
