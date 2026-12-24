"""Blocking calls release the GIL; Ctrl+C and cancel() stop them; an interrupt never loses a queued commit."""

import _thread
import signal
import threading
import time

import constellation as cn
import pytest

# Its one row needs every input row, so the call that parks is execute or the first fetch, whichever waits for it; it
# never ends on its own.
LONG = "UNWIND range(1, 1000000000000000) AS i RETURN count(i)"
RUNNING = 2  # cn_progress: below it a connection is idle or compiles
# The stub's markers hold a commit until the interrupt or lose its outcome; the engine has no such hook.
STUB_ONLY = pytest.mark.skipif(
    not cn.version().startswith("constellation-stub"), reason="needs the stub's slow or unknown commit"
)


@pytest.fixture
def conn():
    with cn.open() as db, db.connect() as c:
        yield c


def once_running(conn, action, ready=lambda: True):
    """Runs action on a second thread once a statement or commit runs on conn and ready() holds: a cancel reaches only
    the call that runs, and the prepare is one of its own."""

    def wait_then_act():
        while conn.progress()["state"] < RUNNING or not ready():
            time.sleep(0)
        action()

    thread = threading.Thread(target=wait_then_act)
    thread.start()
    return thread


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
    before = len(ticks)
    # The cancel waits for 51 ticks, which only come while the query leaves the GIL free.
    once_running(conn, conn.cancel, lambda: len(ticks) - before > 50)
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
    once_running(conn, _thread.interrupt_main)
    with pytest.raises(KeyboardInterrupt):
        run_long(conn)
    with conn.execute("RETURN $a", {"a": 1}) as result:
        assert result.fetchall() == [(1,)]


@STUB_ONLY
@pytest.mark.parametrize("closed", ["reader", "database"])
def test_a_close_waits_for_the_value_another_thread_reads(closed):
    # CN_TEST(u_py_close_during_read)
    with cn.open() as db, db.connect() as conn:
        result = conn.execute("RETURN $a", {"a": ["stub:held_value"]})
        reader = result.next_batch().reader(0, 0)
        assert next(reader)[0] == cn.LIST_BEGIN
        target = reader if closed == "reader" else db

        def close_then_go_on():
            target.close()
            conn.cancel()

        thread = once_running(conn, close_then_go_on)
        assert next(reader) == (cn.SCALAR, "stub:held_value")
        thread.join()
        assert target.closed
        with pytest.raises(cn.Error) as raised:
            next(reader)
        assert raised.value.code == cn.ERR_HANDLE_CLOSED
        if closed == "reader":
            assert db.open_handles()["reader"] == 0


@STUB_ONLY
def test_ctrl_c_during_a_queued_commit(conn):
    conn.begin()
    conn.execute("CREATE ()").close()
    conn.prepare("RETURN $a /* stub:slow_commit */").close()
    once_running(conn, _thread.interrupt_main)
    with pytest.raises(KeyboardInterrupt) as raised:
        conn.commit()
    assert raised.value.commit_csn > 0


@STUB_ONLY
def test_a_handler_that_raises_during_a_queued_commit(conn):
    class Stop(Exception):
        pass

    def handler(number, frame):
        raise Stop

    before = signal.signal(signal.SIGINT, handler)
    try:
        conn.begin()
        conn.execute("CREATE ()").close()
        conn.prepare("RETURN $a /* stub:slow_commit */").close()
        once_running(conn, _thread.interrupt_main)
        with pytest.raises(Stop) as raised:
            conn.commit()
    finally:
        signal.signal(signal.SIGINT, before)
    assert raised.value.commit_csn > 0


@STUB_ONLY
def test_ctrl_c_during_a_commit_with_unknown_outcome(conn):
    conn.begin()
    conn.prepare("RETURN $a /* stub:slow_commit stub:commit_unknown */").close()
    once_running(conn, _thread.interrupt_main)
    with pytest.raises(KeyboardInterrupt) as raised:
        conn.commit()
    error = raised.value.commit_error
    assert error.code == cn.COMMIT_UNKNOWN
    assert conn.parent.commit_outcome(error.token)[0] == 1


@pytest.mark.skipif(cn.version().startswith("constellation-stub"), reason="the stub has no busy connection")
def test_a_second_thread_on_a_busy_connection(conn):
    outcome = []

    def first():
        try:
            run_long(conn)
        except cn.Error as error:
            outcome.append(error.code)

    worker = threading.Thread(target=first)
    worker.start()
    while conn.progress()["state"] < RUNNING:
        time.sleep(0)
    with pytest.raises(cn.Error) as busy:
        conn.execute("RETURN $a", {"a": 1})
    conn.cancel()
    worker.join()
    assert busy.value.code == cn.ERR_BUSY_CONNECTION
    assert outcome == [cn.ERR_CANCELLED]
    with conn.execute("RETURN $a", {"a": 2}) as result:
        assert result.fetchall() == [(2,)]


def test_close_from_another_thread_during_a_query(conn):
    once_running(conn, conn.cancel)
    with pytest.raises(cn.Error):
        run_long(conn)
    closer = threading.Thread(target=conn.parent.close)
    closer.start()
    closer.join()
    conn.close()
