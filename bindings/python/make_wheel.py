"""Builds the abi3 wheel from a built package directory: python make_wheel.py <package dir> <out dir> <version>."""

import base64
import hashlib
import platform
import sys
import sysconfig
import zipfile
from pathlib import Path


def digest(data):
    return "sha256=" + base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()


def build(package, out, version):
    system = sysconfig.get_platform().replace("-", "_").replace(".", "_")
    if sys.platform == "darwin":
        # The extension is built for this machine and its macOS, not for all that this Python was built for.
        system = f"macosx_{platform.mac_ver()[0].partition('.')[0]}_0_{platform.machine()}"
    tag = f"cp311-abi3-{system}"
    info = f"constellation-{version}.dist-info"
    files = {
        f"constellation/{p.name}": p.read_bytes()
        for p in sorted(Path(package).iterdir())
        if p.suffix in (".py", ".pyd", ".so") and p.name != "make_wheel.py"
    }
    files[f"{info}/METADATA"] = (
        f"Metadata-Version: 2.1\nName: constellation\nVersion: {version}\nRequires-Python: >=3.11\n"
        "Summary: An embedded graph database\n"
    ).encode()
    files[f"{info}/WHEEL"] = f"Wheel-Version: 1.0\nGenerator: make_wheel\nRoot-Is-Purelib: false\nTag: {tag}\n".encode()
    record = "".join(f"{name},{digest(data)},{len(data)}\n" for name, data in files.items()) + f"{info}/RECORD,,\n"
    files[f"{info}/RECORD"] = record.encode()
    wheel = Path(out) / f"constellation-{version}-{tag}.whl"
    wheel.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(wheel, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in files.items():
            z.writestr(zipfile.ZipInfo(name, date_time=(2026, 1, 1, 0, 0, 0)), data, zipfile.ZIP_DEFLATED)
    return wheel


if __name__ == "__main__":
    print(build(*sys.argv[1:4]))
