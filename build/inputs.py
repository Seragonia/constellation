"""Usage: python build/inputs.py [--conformance]

Fetches the pinned test inputs into refs/ and downloads/, each checked against its pinned
SHA-256 (SHA-512 where the publisher gives one) or git commit before it is unpacked. The plain set is what the build and
the default tests read; --conformance adds the openGQL TCK and the TinkerPop feature files. Present inputs are kept.
"""

import hashlib
import shutil
import subprocess
import sys
import tempfile
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UCD = "https://www.unicode.org/Public/17.0.0/ucd/"
UCD_FILES = {
    "CaseFolding.txt": "ff8d8fefbf123574205085d6714c36149eb946d717a0c585c27f0f4ef58c4183",
    "DerivedCoreProperties.txt": "24c7fed1195c482faaefd5c1e7eb821c5ee1fb6de07ecdbaa64b56a99da22c08",
    "PropList.txt": "130dcddcaadaf071008bdfce1e7743e04fdfbc910886f017d9f9ac931d8c64dd",
    "UnicodeData.txt": "2e1efc1dcb59c575eedf5ccae60f95229f706ee6d031835247d843c11d96470c",
    "SpecialCasing.txt": "efc25faf19de21b92c1194c111c932e03d2a5eaf18194e33f1156e96de4c9588",
    "Scripts.txt": "9f5e50d3abaee7d6ce09480f325c706f485ae3240912527e651954d2d6b035bf",
    "Blocks.txt": "c0edefaf1a19771e830a82735472716af6bf3c3975f6c2a23ffbe2580fbbcb15",
    "PropertyValueAliases.txt": "64e9a5f76f7a1e8b5a47d6a1f9a26522a251208f5276bdfa1559dac7cf2e827a",
}
# (repository, commit, folder under the root)
REPOS = [
    ("https://github.com/opencypher/openCypher.git", "677cbafabb8c3c5eed458fd3b1ec0daec8d67d23", "refs/openCypher"),
    ("https://github.com/opengql/grammar.git", "16ea71bd320ad07fd2c46a3066afbaef7d226922", "refs/opengql"),
]
# (url, algorithm, digest, folder under the root, member prefixes to unpack; empty unpacks all)
ARCHIVES = [
    (
        "https://codeload.github.com/w3c/rdf-tests/zip/c68f23406f98e880073304552177a43836735e63",
        "sha256",
        "cb81bd0cf986607f87022883e79b6ed4dcffc703fd339f25a5243eaedb7e12dd",
        "downloads/rdf-tests-c68f2340",
        ["sparql/sparql10/", "sparql/sparql11/", "rdf/rdf11/", "LICENSE.md"],
    ),
]
CONFORMANCE_ARCHIVES = [
    (
        "https://codeload.github.com/opengql/tck/zip/d5f9e882aa35a40e08400b09ce943c31fd57c7c1",
        "sha256",
        "fbd9b8a62ed283aa86ccf9204b6886dec7ebd7354f04722abb1c9ca691ac00f3",
        "downloads/opengql-tck-d5f9e882",
        [],
    ),
    (
        "https://archive.apache.org/dist/tinkerpop/3.8.3/apache-tinkerpop-3.8.3-src.zip",
        "sha512",
        "102c48427c3c380e15ade6da23791333f86eb9d191d0e9dcccf88b2982d26e767d8c0b4ac602e6286bd9cbf4865ddd9e56a87eacf1fd7adbde869c51960affbf",
        "downloads/apache-tinkerpop-3.8.3-src",
        ["gremlin-test/src/main/resources/", "data/", "gremlin-language/src/main/antlr4/", "LICENSE", "NOTICE"],
    ),
]


def fetch(url, algorithm, digest, out):
    with urllib.request.urlopen(url) as response, out.open("wb") as file:
        shutil.copyfileobj(response, file)
    got = hashlib.new(algorithm, out.read_bytes()).hexdigest()
    if got != digest:
        out.unlink()
        sys.exit(f"inputs.py: {algorithm} mismatch for {url}: {got}")


def unpack(url, algorithm, digest, folder, prefixes):
    dest = ROOT / folder
    if dest.exists():
        return
    with tempfile.TemporaryDirectory() as work:
        archive = Path(work) / "archive.zip"
        fetch(url, algorithm, digest, archive)
        with zipfile.ZipFile(archive) as zipped:
            # Each archive holds one top folder; the prefixes are relative to it.
            for name in zipped.namelist():
                inner = name.partition("/")[2]
                if not prefixes or any(inner.startswith(prefix) for prefix in prefixes):
                    zipped.extract(name, Path(work) / "out")
        shutil.move(str(Path(work) / "out"), str(dest))
    print(f"{folder} ready")


def clone(url, commit, folder):
    dest = ROOT / folder
    if dest.exists():
        return
    dest.mkdir(parents=True)
    for argv in (["init", "-q"], ["fetch", "-q", "--depth", "1", url, commit], ["checkout", "-q", "FETCH_HEAD"]):
        subprocess.run(["git", "-C", str(dest), *argv], check=True)
    print(f"{folder} ready at {commit}")


def main():
    conformance = sys.argv[1:] == ["--conformance"]
    if sys.argv[1:] not in ([], ["--conformance"]):
        sys.exit(__doc__)
    ucd = ROOT / "downloads" / "ucd-17.0.0"
    if not ucd.exists():
        ucd.mkdir(parents=True)
        for name, digest in UCD_FILES.items():
            fetch(UCD + name, "sha256", digest, ucd / name)
        print("downloads/ucd-17.0.0 ready")
    for repo in REPOS:
        clone(*repo)
    for archive in ARCHIVES + (CONFORMANCE_ARCHIVES if conformance else []):
        unpack(*archive)


if __name__ == "__main__":
    main()
