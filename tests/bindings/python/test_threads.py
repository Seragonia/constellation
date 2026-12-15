"""Blocking calls release the GIL; Ctrl+C and cancel() stop them; an interrupt never loses a queued commit."""

import _thread
import threading
import time

import constellation as cn
import pytest

# Its one row needs every input row, so the call that parks is execute or the first fetch, whichever waits for it.
LONG = "UNWIND range(1, 1000000000) AS i RETURN count(i)"
# The stub's markers hold a commit for 300 ms or lose its outcome; the engine has no such hook.
STUB_ONLY = pytest.mark.skipif(
    not cn.version().startswith("constellation-stub"), reason="needs the stub's slow or unknown commit"
)


@pytest.fixture
def conn():
    with cn.open() as db, db.connect() as c:
        yield c


def later(seconds, action):
    timer = threading.Timer(seconds, action)
    timer.start()
    return timer


def run_long(conn):
    with conn.execute(LONG) as result:
        result.fetchall()


def test_other_threads_run_during_a_query(conn):
    # CN_TEST(u_py_gil)
    ticks = []
    stop = threading.Event()

    def count():
        while not stop.is_set():
            ticks.append(1)
            time.sleep(0.001)

    counter = threading.Thread(target=count)
    counter.start()
    later(0.5, conn.cancel)
    before = len(ticks)
    try:
        with pytest.raises(cn.Error) as raised:
            run_long(conn)
        during = len(ticks) - before
    finally:
        stop.set()
        counter.join()
    assert raised.value.code == cn.ERR_CANCELLED
    assert during > 50


def test_ctrl_c_stops_a_query(conn):
    # CN_TEST(u_py_signals)
    later(0.3, _thread.interrupt_main)
    start = time.monotonic()
    with pytest.raises(KeyboardInterrupt):
        run_long(conn)
    assert time.monotonic() - start < 5
    with conn.execute("RETURN $a", {"a": 1}) as result:
        assert result.fetchall() == [(1,)]


@STUB_ONLY
def test_ctrl_c_during_a_queued_commit(conn):
    conn.begin()
    conn.execute("CREATE ()").close()
    conn.prepare("RETURN $a /* stub:slow_commit */").close()
    later(0.1, _thread.interrupt_main)
    with pytest.raises(KeyboardInterrupt) as raised:
        conn.commit()
    assert raised.value.commit_csn > 0


@STUB_ONLY
def test_ctrl_c_during_a_commit_with_unknown_outcome(conn):
    conn.begin()
    conn.prepare("RETURN $a /* stub:slow_commit stub:commit_unknown */").close()
    later(0.1, _thread.interrupt_main)
    with pytest.raises(KeyboardInterrupt) as raised:
        conn.commit()
    error = raised.value.commit_error
    assert error.code == cn.COMMIT_UNKNOWN
    assert conn.parent.commit_outcome(error.token)[0] == 1


@pytest.mark.skipif(cn.version().startswith("constellation-stub"), reason="the stub has no busy connection")
def test_a_second_thread_on_a_busy_connection(conn):
    started, outcome = threading.Event(), []

    def first():
        started.set()
        try:
            run_long(conn)
        except cn.Error as error:
            outcome.append(error.code)

    worker = threading.Thread(target=first)
    worker.start()
    started.wait()
    busy, deadline = None, time.monotonic() + 5
    while busy is None and time.monotonic() < deadline:
        try:
            conn.execute("RETURN $a", {"a": 1}).close()
        except cn.Error as error:
            busy = error.code
    conn.cancel()
    worker.join()
    assert busy == cn.ERR_BUSY_CONNECTION
    assert outcome == [cn.ERR_CANCELLED]
    with conn.execute("RETURN $a", {"a": 2}) as result:
        assert result.fetchall() == [(2,)]


def test_close_from_another_thread_during_a_query(conn):
    later(0.3, conn.cancel)
    with pytest.raises(cn.Error):
        run_long(conn)
    closer = threading.Thread(target=conn.parent.close)
    closer.start()
    closer.join()
    conn.close()
