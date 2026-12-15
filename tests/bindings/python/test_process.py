"""Process-level behaviour: interpreter exit with open handles, spawn, sub-interpreters, an idle import."""

import multiprocessing
import os
import subprocess
import sys
import textwrap
from pathlib import Path

import pytest


def run(code):
    """Runs code in a fresh interpreter that finds the package through PYTHONPATH."""
    return subprocess.run(  # noqa: S603 - our own interpreter and code
        [sys.executable, "-c", textwrap.dedent(code)], capture_output=True, text=True, timeout=60, check=False
    )


def test_exit_with_open_handles():
    # CN_TEST(u_py_exit)
    done = run(
        """
        import constellation as cn
        db = cn.open()
        conn = db.connect()
        stmt = conn.prepare("RETURN $a")
        result = conn.execute("UNWIND range(1, 3000) AS i RETURN i")
        batch = result.next_batch()
        cycle = [db, conn, stmt, result, batch]
        cycle.append(cycle)
        print("ok")
        """
    )
    assert (done.returncode, done.stdout.strip(), done.stderr) == (0, "ok", "")


def test_exit_while_a_thread_queries():
    done = run(
        """
        import sys, threading, time
        import constellation as cn
        conn = cn.open().connect()
        LONG = "UNWIND range(1, 1000000000) AS i RETURN count(i)"
        threading.Thread(target=lambda: conn.execute(LONG).fetchall(), daemon=True).start()
        time.sleep(0.3)
        sys.exit(0)
        """
    )
    assert (done.returncode, done.stderr) == (0, "")


def test_exit_with_an_open_result():
    done = run(
        """
        import constellation as cn
        result = cn.open().connect().execute("UNWIND range(1, 3000) AS i RETURN i")
        print(len(result.next_batch()))
        """
    )
    assert (done.returncode, done.stderr) == (0, "")
    assert int(done.stdout) > 0


def echo_in_child(value):
    import constellation as cn

    with cn.open() as db, db.connect() as conn, conn.execute("RETURN $a", {"a": value}) as result:
        return result.fetchall()[0][0], os.getpid()


def test_spawned_children_open_their_own_database():
    # CN_TEST(u_py_spawn)
    import constellation as cn

    with cn.open() as db, db.connect():
        with multiprocessing.get_context("spawn").Pool(2) as pool:
            results = pool.map(echo_in_child, ["a", "b"])
        assert [value for value, _ in results] == ["a", "b"]
        assert all(pid != os.getpid() for _, pid in results)


def test_sub_interpreter_import_refused():
    # CN_TEST(u_py_subinterp)
    done = run(
        """
        import _xxsubinterpreters as interpreters
        interp = interpreters.create()
        interpreters.run_string(interp, '''
        try:
            import constellation
        except ImportError as error:
            assert "sub-interpreters" in str(error), error
        else:
            raise SystemError("imported in a sub-interpreter")
        ''')
        import constellation
        print(constellation.version())
        """
    )
    assert done.returncode == 0, done.stderr
    assert done.stdout.strip()


@pytest.mark.skipif(sys.platform != "win32" and not Path("/proc/self/task").is_dir(), reason="no thread listing")
def test_import_starts_nothing():
    # CN_TEST(u_py_import_idle)
    done = run(
        """
        import os, sys, threading

        def threads():
            if sys.platform != "win32":
                return len(os.listdir("/proc/self/task"))
            import ctypes
            from ctypes import wintypes

            class Entry(ctypes.Structure):
                _fields_ = [(n, wintypes.DWORD) for n in ("size", "usage", "tid", "pid", "base", "delta", "flags")]

            k32 = ctypes.WinDLL("kernel32", use_last_error=True)
            k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
            snap = k32.CreateToolhelp32Snapshot(4, 0)
            entry = Entry(ctypes.sizeof(Entry))
            count, ok = 0, k32.Thread32First(snap, ctypes.byref(entry))
            while ok:
                count += entry.pid == os.getpid()
                ok = k32.Thread32Next(snap, ctypes.byref(entry))
            k32.CloseHandle(wintypes.HANDLE(snap))
            return count

        def files():
            if sys.platform != "win32":
                return len(os.listdir("/proc/self/fd"))
            import ctypes
            count, k32 = ctypes.c_ulong(), ctypes.windll.kernel32
            k32.GetProcessHandleCount(k32.GetCurrentProcess(), ctypes.byref(count))
            return count.value

        import ctypes, ctypes.wintypes, datetime, decimal, io, struct, uuid, zoneinfo  # noqa: F401
        before = threads(), threading.active_count(), files()
        import constellation
        after = threads(), threading.active_count(), files()
        print(before, after)
        assert before == after, (before, after)
        """
    )
    assert done.returncode == 0, done.stdout + done.stderr
