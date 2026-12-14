"""The binding against the engine itself: statements the engine runs, not the test stub's."""

import datetime as dt
import decimal
import io
import threading
import uuid

import constellation as cn
import pytest

pytestmark = pytest.mark.skipif(cn.version().startswith("constellation-stub"), reason="needs the engine")


@pytest.fixture
def db(tmp_path):
    with cn.open(str(tmp_path / "engine.cndb"), create=True, flags=cn.OPEN_ALLOW_UNVERIFIED_FS) as d:
        yield d


@pytest.fixture
def conn(db):
    with db.connect() as c:
        yield c


def echo(conn, value):
    with conn.execute("RETURN $a", {"a": value}) as result:
        return result.fetchall()[0][0]


@pytest.mark.parametrize(
    "value",
    [
        None,
        True,
        -(1 << 63),
        (1 << 63) - 1,
        1.5,
        "",
        "été",
        b"\x00\xff",
        decimal.Decimal("-12.340"),
        10**30,
        dt.date(2024, 2, 29),
        dt.time(23, 59, 59, 999_999),
        dt.datetime(2024, 3, 31, 2, 30),
        dt.datetime(2024, 3, 31, 2, 30, tzinfo=dt.timezone(dt.timedelta(hours=2))),
        uuid.UUID(int=0x0123456789ABCDEF0123456789ABCDEF),
        cn.Duration(14, -3, 7, 500),
        cn.Vector.of([1.0, -2.5]),
        cn.RdfTerm(1, "http://example.org/a", "", ""),
        [1, "two", [3.0, None], {"k": b"v"}],
        {"z": 1, "a": {"inner": [True]}, "": 0},
    ],
)
def test_parameters_round_trip(conn, value):
    # CN_TEST(u_py_engine)
    assert echo(conn, value) == value


def test_array_parameters(conn):
    np = pytest.importorskip("numpy")
    values = np.arange(6, dtype=np.float32)
    with conn.execute("RETURN size($a)", {"a": values}) as result:
        assert result.fetchall() == [(6,)]
    assert echo(conn, values.reshape(2, 3)) == values.reshape(2, 3).tolist()


def test_large_values(conn):
    text = "x" * 70_000 + "é"
    assert echo(conn, text) == text
    assert echo(conn, ["a", text]) == ["a", text]
    assert echo(conn, {"k": text}) == {"k": text}
    with conn.execute("RETURN $a", {"a": text}) as result, next(result) as batch:
        with pytest.raises(cn.ValueTooLargeError):
            batch.value(0, 0, max_bytes=10)
        with batch.open(0, 0) as f:
            assert f.read().decode() == text


def test_elements_and_paths(conn):
    conn.execute("CREATE (:Person {name: 'a'})-[:KNOWS {since: 2020}]->(:Person {name: 'b'})").close()
    with conn.execute("MATCH p = (x:Person)-[r:KNOWS]->(y) RETURN x, r, y, p, x.name, r.since") as result:
        x, r, y, p, name, since = result.fetchall()[0]
    assert isinstance(x, cn.Node) and isinstance(r, cn.Relationship) and isinstance(y, cn.Node)
    assert (r.start, r.end) == (x.id, y.id)
    assert list(p) == [x, r, y]
    assert (name, since) == ("a", 2020)
    with conn.execute("MATCH (x:Person {name: 'a'})-[r:KNOWS]->() RETURN x, r") as result, next(result) as batch:
        x, r = batch.value(0, 0), batch.value(1, 0)
        assert batch.labels(x) == ["Person"]
        assert batch.properties(x) == {"name": "a"}
        assert batch.property(x, "name") == "a"
        assert batch.property(x, "missing") is None
        assert batch.labels(r) == ["KNOWS"]
        assert batch.properties(r) == {"since": 2020}


def test_transactions(db, conn):
    conn.begin()
    assert conn.commit() == 0
    conn.begin()
    conn.execute("CREATE (:T {v: 1})").close()
    conn.rollback()
    conn.begin()
    conn.execute("CREATE (:T {v: 2})").close()
    with db.connect() as other, other.execute("MATCH (t:T) RETURN count(t)") as result:
        assert result.fetchall() == [(0,)]
    assert conn.commit() > 0
    with conn.execute("MATCH (t:T) RETURN t.v") as result:
        assert result.fetchall() == [(2,)]


def test_reopen(tmp_path):
    path = str(tmp_path / "reopen.cndb")
    with cn.open(path, create=True, flags=cn.OPEN_ALLOW_UNVERIFIED_FS) as d, d.connect() as c:
        c.execute("CREATE (:K {v: 'kept'})").close()
    with cn.open(path, must_exist=True, flags=cn.OPEN_ALLOW_UNVERIFIED_FS) as d, d.connect() as c, c.execute("MATCH (k:K) RETURN k.v") as result:
        assert result.fetchall() == [("kept",)]


def test_errors_carry_messages(conn):
    with pytest.raises(cn.Error) as raised:
        conn.prepare("RETRUN 1")
    assert raised.value.code == cn.ERR_SYNTAX
    assert str(raised.value).startswith("CN_ERR_SYNTAX: ")
    with pytest.raises(cn.Error) as raised:
        conn.execute("RETURN 1 / $z", {"z": 0}).close()
    assert raised.value.code != cn.ERR_SYNTAX
    assert str(raised.value).split(": ", 1)[1]
    with pytest.raises(cn.Error) as raised, conn.prepare("RETURN $missing") as stmt:
        stmt.execute()
    assert raised.value.code == cn.ERR_SEMANTIC
    with pytest.raises(cn.Error, match="parameter 'extra'") as raised:
        conn.execute("RETURN $x", {"x": 1, "extra": 2})
    assert raised.value.code == cn.ERR_ARGUMENT and raised.value.name == "extra"


def test_cancel_from_another_thread(conn):
    endless = "UNWIND range(1, 5000) AS a UNWIND range(1, 5000) AS b UNWIND range(1, 5000) AS c RETURN count(*)"
    timer = threading.Timer(0.3, conn.cancel)
    timer.start()
    with pytest.raises(cn.Error) as raised:
        conn.execute(endless).close()
    timer.join()
    assert raised.value.code == cn.ERR_CANCELLED
    assert echo(conn, 1) == 1


def test_million_digit_decimal(tmp_path):
    # CN_TEST(x_api_roundtrip)
    digits = ("123456789" * 111112)[:1_000_000]
    big = decimal.Decimal("-" + digits[:-3] + "." + digits[-3:])
    whole = int(decimal.Decimal(digits))
    path = str(tmp_path / "decimal.cndb")
    with cn.open(path, create=True, flags=cn.OPEN_ALLOW_UNVERIFIED_FS) as db, db.connect() as conn:
        assert echo(conn, big) == big
        conn.execute("CREATE (:D {d: $d, i: $i})", {"d": big, "i": whole}).close()
    with cn.open(path, flags=cn.OPEN_ALLOW_UNVERIFIED_FS) as db, db.connect() as conn:
        with conn.execute("MATCH (n:D) RETURN n.d, n.i, n.d = $d", {"d": big}) as result:
            rows = result.fetchall()
    assert rows == [(big, whole, True)] and rows[0][0].as_tuple() == big.as_tuple()


def test_copy_to_a_sink_and_back(conn):
    conn.execute("UNWIND range(1, 50) AS i CREATE (:P {id: i, name: 'n' + toString(i)})").close()
    out = io.BytesIO()
    with conn.prepare("COPY (MATCH (p:P) RETURN p.id AS id, p.name AS name ORDER BY id) TO $out") as stmt:
        stmt.bind_sink("out", out)
        with stmt.execute() as result:
            assert result.fetchall() == [(50,)]
    assert out.getvalue().startswith(b'"id","name"\n1,"n1"\n2,"n2"\n')
    with conn.prepare("COPY Q FROM $src {key: 'id', header: true}") as stmt:
        stmt.bind_source("src", io.BytesIO(out.getvalue()))
        stmt.execute().close()
    with conn.execute("MATCH (p:P), (q:Q {id: p.id}) WHERE q.name = p.name RETURN count(*)") as result:
        assert result.fetchall() == [(50,)]
    with conn.prepare("COPY (MATCH (p:P) RETURN p) TO $out") as stmt, pytest.raises(cn.Error) as raised:
        stmt.bind_sink("out", io.BytesIO())
        stmt.execute().close()
    assert raised.value.code == cn.ERR_EXPORT_LOSSY
