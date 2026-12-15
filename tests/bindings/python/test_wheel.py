"""The abi3 wheel: a valid RECORD, no DLL beyond Windows and Python, and the 3.11 build runs in a newer Python."""

import base64
import hashlib
import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import zipfile
from pathlib import Path

import constellation
import pytest

# Loaded by path: a sys.path entry would make later tests in this process import the source package.
_MAKE_WHEEL = Path(__file__).resolve().parents[3] / "bindings" / "python" / "make_wheel.py"
_spec = importlib.util.spec_from_file_location("make_wheel", _MAKE_WHEEL)
make_wheel = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(make_wheel)


@pytest.fixture(scope="module")
def wheel(tmp_path_factory):
    return make_wheel.build(Path(constellation.__file__).parent, tmp_path_factory.mktemp("wheel"), "0.1.0")


def test_record_matches_contents(wheel):
    assert "-cp311-abi3-" in wheel.name
    with zipfile.ZipFile(wheel) as z:
        rows = [line.split(",") for line in z.read("constellation-0.1.0.dist-info/RECORD").decode().splitlines()]
        for name, hashed, size in rows:
            if name.endswith("RECORD"):
                continue
            data = z.read(name)
            expected = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()
            assert (hashed, int(size)) == (f"sha256={expected}", len(data))
        assert any(n.startswith("constellation/_constellation.") for n in z.namelist())


def newer_python():
    for command in (["py", "-3.13"], ["python3.13"]):
        if shutil.which(command[0]):
            done = subprocess.run([*command, "-c", "print(1)"], capture_output=True, check=False)  # noqa: S603
            if done.returncode == 0:
                return command
    return None


def pe_imports(data):
    """The lower-case DLL names in a PE file's import and delay-import tables."""
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    sections, optional_size = struct.unpack_from("<H12xH", data, pe + 6)
    optional = pe + 24
    directories = optional + (112 if struct.unpack_from("<H", data, optional)[0] == 0x20B else 96)
    table = optional + optional_size

    def offset(rva):
        for i in range(sections):
            size, address, _, raw = struct.unpack_from("<IIII", data, table + 40 * i + 8)
            if address <= rva < address + size:
                return rva - address + raw
        raise ValueError(rva)

    def name(rva):
        at = offset(rva)
        return data[at : data.index(b"\0", at)].decode("ascii").lower()

    names = []
    for index, stride, field in ((1, 20, 12), (13, 32, 4)):
        rva = struct.unpack_from("<I", data, directories + 8 * index)[0]
        if rva == 0:
            continue
        at = offset(rva)
        while struct.unpack_from("<I", data, at + field)[0] != 0:
            names.append(name(struct.unpack_from("<I", data, at + field)[0]))
            at += stride
    return names


def extra_dlls(path, host):
    allowed = {"kernel32.dll", "bcrypt.dll", "ntdll.dll", *host}
    return [n for n in pe_imports(Path(path).read_bytes()) if n not in allowed and not n.startswith("api-ms-win-")]


@pytest.mark.skipif(sys.platform != "win32", reason="the PE import table")
def test_extension_needs_no_extra_dll(wheel, tmp_path):
    folder = tmp_path / "é"
    with zipfile.ZipFile(wheel) as z:
        z.extractall(folder)
    [module] = (folder / "constellation").glob("_constellation*.pyd")
    assert extra_dlls(module, {"python3.dll"}) == []
    jni = os.environ.get("CN_JNI_LIBRARY")
    if jni:
        assert extra_dlls(jni, set()) == []
    command = newer_python() or [sys.executable]
    code = (
        "import sys; sys.path.insert(0, sys.argv[1]); import constellation as cn\n"
        "with cn.open() as db, db.connect() as c, c.execute('RETURN $a', {'a': 1}) as r:\n"
        "    assert r.fetchall() == [(1,)], r\n"
    )
    done = subprocess.run(  # noqa: S603
        [*command, "-I", "-c", code, str(folder)], capture_output=True, text=True, timeout=60, check=False
    )
    assert done.returncode == 0, done.stderr


def test_wheel_imports_in_python_313(wheel, tmp_path):
    command = newer_python()
    if command is None:
        pytest.skip("Python 3.13 is not installed")
    with zipfile.ZipFile(wheel) as z:
        z.extractall(tmp_path)
    code = (
        f"import sys; sys.path.insert(0, {str(tmp_path)!r}); import constellation as cn\n"
        "with cn.open() as db, db.connect() as c, c.execute('RETURN $a', {'a': [1, 'x']}) as r:\n"
        "    assert r.fetchall() == [([1, 'x'],)], r\n"
        "print(sys.version_info[:2])"
    )
    done = subprocess.run([*command, "-I", "-c", code], capture_output=True, text=True, timeout=60, check=False)  # noqa: S603
    assert done.returncode == 0, done.stderr
    assert done.stdout.strip() == "(3, 13)"
