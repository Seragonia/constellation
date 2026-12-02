"""Runs the tgen command line to write one seeded data set to a file."""

import subprocess
from pathlib import Path


def generate(exe, kind, out, seed=1, **sizes):
    """Runs tgen KIND with --seed and one --name value per keyword in sizes, writing to out."""
    args = [str(exe), kind, "--out", str(out), "--seed", str(seed)]
    for name, value in sizes.items():
        args += [f"--{name}", str(value)]
    subprocess.run(args, check=True)  # noqa: S603 the arguments are built here from the caller's values
    return Path(out)


def edges(exe, shape, out, **sizes):
    """Writes CSV lines "src,dst"; shape is "uniform" or "powerlaw"; sizes are nodes= and edges=."""
    return generate(exe, f"{shape}-edges", out, **sizes)


def decimal_literal(exe, out, zeros, seed=1):
    """Writes one N-Triples line whose object is the decimal 0.<zeros zeros>1."""
    return generate(exe, "decimal-literal", out, seed, zeros=zeros)
