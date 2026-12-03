"""The abi3 wheel: a valid RECORD, and the 3.11 build imports and runs in a newer Python."""

import base64
import hashlib
import importlib.util
import shutil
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
