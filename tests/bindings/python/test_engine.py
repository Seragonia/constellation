"""The binding against the engine itself: statements the engine runs, not the test stub's."""

import collections
import datetime as dt
import decimal
import enum
import io
import threading
import time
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


def test_numpy_and_pandas_parameters(conn):
    np = pytest.importorskip("numpy")
    pd = pytest.importorskip("pandas")
    stamp = cn.Temporal(cn._values.LOCAL_DATETIME, 19723, 36_000_123_456_789)
    assert echo(conn, pd.Timestamp("2024-01-01 10:00:00.123456789")) == stamp
    assert echo(conn, np.datetime64("2024-01-01T10:00:00.123456789")) == stamp
    assert echo(conn, np.array(["2024-01-01T10:00:00.123456789", "NaT"], dtype="datetime64[ns]")) == [stamp, None]
    assert echo(conn, pd.Timedelta("1 day 3ns")) == cn.Duration(0, 1, 0, 3)
    assert echo(conn, np.timedelta64(-5, "ns")) == cn.Duration(0, 0, -1, 999_999_995)
    assert echo(conn, [np.int64(1), {"a": np.float32(2.5)}]) == [1, {"a": 2.5}]


def test_pytz_zone_is_kept(conn):
    pytz = pytest.importorskip("pytz")
    value = pytz.timezone("Europe/Paris").localize(dt.datetime(2024, 6, 1, 12))
    assert echo(conn, value).tzinfo.key == "Europe/Paris"


def test_duration_nanos_carry_into_seconds(conn):
    assert echo(conn, cn.Duration(0, 0, 0, -5)) == cn.Duration(0, 0, -1, 999_999_995)
    assert echo(conn, cn.Duration(1, 2, 3, 2_000_000_001)) == cn.Duration(1, 2, 5, 1)


def test_use_after_the_database_closed(tmp_path):
    db = cn.open(str(tmp_path / "closed.cndb"), create=True, flags=cn.OPEN_ALLOW_UNVERIFIED_FS)
    conn = db.connect()
    db.close()
    with pytest.raises(cn.Error, match="closed") as raised:
        conn.execute("RETURN 1")
    assert raised.value.code == cn.ERR_HANDLE_CLOSED


def test_fetchone(conn):
    with conn.execute("UNWIND range(1, 1500) AS i RETURN i") as result:
        assert [result.fetchone() for _ in range(2)] == [(1,), (2,)]
        assert len(result.fetchall()) == 1498
        assert result.fetchone() is None


def test_summary_counts_changes(conn):
    with conn.execute("CREATE (:A:B {x: 1})-[:R]->(:A)") as result:
        result.fetchall()
        summary = result.summary()
    assert (summary["nodes_created"], summary["relationships_created"], summary["properties_set"]) == (2, 1, 1)
    assert summary["labels_added"] == 3
    with conn.execute("MATCH (a:A) DETACH DELETE a") as result:
        result.fetchall()
        summary = result.summary()
    assert (summary["nodes_deleted"], summary["relationships_deleted"]) == (2, 1)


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


def test_gremlin_typed_keys(conn):
    conn.execute("CREATE (:P {name: 'a', age: 1}), (:P {name: 'b', age: 2})").close()

    def gremlin(text):
        with conn.prepare(text, cn.GREMLIN) as stmt, stmt.execute() as result:
            return result.fetchall()[0][0]

    assert gremlin("g.V().groupCount().by('age')") == {1: 1, 2: 1}
    assert gremlin("g.V().groupCount().by(values('name').fold())") == {("a",): 1, ("b",): 1}
    assert gremlin("g.V().has('age', 1).groupCount().by(valueMap('name'))") == {(("name", ("a",)),): 1}
    assert gremlin("g.V().group().by(values('age').fold()).by(values('name').fold())") == {(1,): ["a"], (2,): ["b"]}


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
    path = str(tmp_path / "été.cndb")
    with cn.open(path, create=True, flags=cn.OPEN_ALLOW_UNVERIFIED_FS) as d, d.connect() as c:
        c.execute("CREATE (:K {v: 'kept'})").close()
    with (
        cn.open(path, must_exist=True, flags=cn.OPEN_ALLOW_UNVERIFIED_FS) as d,
        d.connect() as c,
        c.execute("MATCH (k:K) RETURN k.v") as result,
    ):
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
    assert "$missing" in str(raised.value)
    with pytest.raises(cn.Error, match="parameter 'extra': the statement has no such parameter") as raised:
        conn.execute("RETURN $x", {"x": 1, "extra": 2})
    assert raised.value.code == cn.ERR_ARGUMENT and raised.value.name == "extra"
    with (
        pytest.raises(cn.Error, match="a node, relationship or path cannot be a parameter") as raised,
        conn.prepare("RETURN $n") as stmt,
    ):
        stmt.bind("n", cn.Node(1, 1))
    assert raised.value.code == cn.ERR_UNSUPPORTED and raised.value.name == "n"


def test_cancel_from_another_thread(conn):
    endless = "UNWIND range(1, 5000) AS a UNWIND range(1, 5000) AS b UNWIND range(1, 5000) AS c RETURN count(*)"

    def cancel_once_running():
        while conn.progress()["state"] < 2:  # idle or compiling
            time.sleep(0)
        conn.cancel()

    canceller = threading.Thread(target=cancel_once_running)
    canceller.start()
    with pytest.raises(cn.Error) as raised:
        conn.execute(endless).close()
    canceller.join()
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


def test_long_lists_of_scalars(conn):
    class Color(enum.IntEnum):
        RED = 7

    odd = [2**70, [1, "x"], {"k": 1.5}, dt.date(2024, 2, 29), None]
    for size in (0, 127, 128, 129, 1000):
        for item in odd:
            value = [i + 0.5 if i % 2 else i for i in range(size)]
            value += [item, *value, item]
            assert echo(conn, value) == value
            assert echo(conn, tuple(value)) == value
    got = echo(conn, [Color.RED, True, "é", b"\x00"])
    assert got == [7, True, "é", b"\x00"] and type(got[0]) is int
    with pytest.raises(UnicodeEncodeError):
        echo(conn, [1.0, "\ud800"])
    assert echo(conn, [1.0]) == [1.0]


def test_named_tuples_bind_as_lists(conn):
    point = collections.namedtuple("point", "x y")
    assert echo(conn, point(1, 2)) == [1, 2]
    assert echo(conn, {"p": [point(1, 2.5)]}) == {"p": [[1, 2.5]]}
    assert echo(conn, [cn.Duration(1, 2, 3, 4)]) == [cn.Duration(1, 2, 3, 4)]


def test_integers_out_of_range(conn):
    for wrong in ({"threads": 2**32 + 1}, {"busy_timeout_ms": -1}, {"memory_limit": 2**64}):
        with pytest.raises(OverflowError):
            cn.open(**wrong)
    with conn.execute("RETURN 5") as result, result.next_batch() as batch:
        for col, row in ((2**32, 0), (0, 2**32), (-1, 0)):
            with pytest.raises(OverflowError):
                batch.value(col, row)


def test_long_parameter_names(conn):
    for name in ("a" * 63, "a" * 1025, "é" * 40_000):
        with conn.prepare(f"RETURN ${name}") as stmt:
            assert stmt.param_names() == [name]


def test_large_value_read_at_and_past_its_end(conn):
    text = "abcdefgh" * 40_000
    with conn.execute("RETURN $a", {"a": text}) as result, result.next_batch() as batch:
        with batch.open(0, 0) as file:
            file.seek(len(text) - 3)
            assert file.read(10) == b"fgh" and file.read(10) == b""
            file.seek(5, io.SEEK_END)
            assert file.read(1) == b""
            file.seek(0)
            assert file.read() == text.encode()


class Trickle(io.RawIOBase):
    """A raw file that takes at most 7 bytes a call."""

    def __init__(self, wrote=7):
        super().__init__()
        self.wrote, self.got = wrote, b""

    def writable(self):
        return True

    def write(self, data):
        self.got += bytes(data[: self.wrote])
        return min(self.wrote, len(data))


def test_a_sink_that_takes_part_of_the_bytes(conn):
    query = "COPY (UNWIND range(1, 500) AS i RETURN i) TO $out"
    whole, part = io.BytesIO(), Trickle()
    for sink in (whole, part):
        with conn.prepare(query) as stmt:
            stmt.bind_sink("out", sink)
            stmt.execute().close()
    assert part.got == whole.getvalue() and len(part.got) > 7
    with conn.prepare(query) as stmt, pytest.raises(cn.Error) as raised:
        stmt.bind_sink("out", Trickle(0))
        stmt.execute().close()
    assert raised.value.code == cn.ERR_IO and isinstance(raised.value.__cause__, ValueError)


def test_paths_are_path_like(tmp_path):
    temp = tmp_path / "temp"
    temp.mkdir()
    options = {"create": True, "flags": cn.OPEN_ALLOW_UNVERIFIED_FS, "file_access": cn.FS_GRANTED_ONLY}
    with cn.open(tmp_path / "paths.cndb", temp_dir=temp, **options) as db:
        db.grant(tmp_path, write=True)
