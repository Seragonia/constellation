"""Writes vec_cases.inc: queries with rows of binary64 coordinates, each row's distance under every metric rounded once
from Python's exact integers, and the exact order of each row against the one before."""

import math
import random
import struct
from fractions import Fraction
from pathlib import Path

GROUPS = 300
ROWS = 6
DIMS_MAX = 5
UNIT = 2148  # the accumulators' bit 0 is 2^-2148
K = 8700  # 2^-K is far below every rounding boundary of a cosine distance above 2^-8457
MAX = 1.7976931348623157e308
P_ZERO, P_SPECIAL, P_INTEGER = 0.08, 0.14, 0.2
P_EQUAL, P_SCALED, P_NEIGHBOUR = 0.15, 0.3, 0.45
L2SQ, COSINE, NEG_IP = 1, 2, 3
A = float.fromhex("0x1.0000000000001p-511")


def bits_of(value: float) -> int:
    return struct.unpack("<Q", struct.pack("<d", value))[0]


def rounded(total: Fraction) -> float:
    try:
        return float(total)
    except OverflowError:
        return math.inf if total > 0 else -math.inf


def coordinate(rng: random.Random, low: int, high: int) -> float:
    pick = rng.random()
    if pick < P_ZERO:
        return 0.0
    if pick < P_SPECIAL:
        return rng.choice([5e-324, MAX, 2.0**-1022, 1.0, 2.0**-511]) * rng.choice([1, -1])
    if pick < P_INTEGER:
        return float(rng.randint(-128, 127))
    return math.ldexp(rng.random() + 0.5, rng.randint(low, high)) * rng.choice([1, -1])


def nonzero(rng: random.Random, n: int, low: int, high: int) -> list[float]:
    while True:
        v = [coordinate(rng, low, high) for _ in range(n)]
        if any(x != 0 for x in v):
            return v


def related(rng: random.Random, query: list[float], low: int, high: int) -> list[float]:
    pick = rng.random()
    if pick < P_EQUAL:
        return list(query)
    if pick < P_SCALED:
        scale = math.ldexp(1.0, rng.randint(-60, 60)) * rng.choice([1, -1])
        v = [x * scale for x in query]
        if all(math.isfinite(x) for x in v) and any(x != 0 for x in v):
            return v
    if pick < P_NEIGHBOUR:
        # One coordinate moved by an ulp or two, so distances differ only far below the rounding.
        v = list(query)
        i = rng.randrange(len(v))
        v[i] = math.nextafter(v[i], rng.choice([math.inf, -math.inf]))
        if math.isfinite(v[i]) and any(x != 0 for x in v):
            return v
    return nonzero(rng, len(query), low, high)


def cosine_parts(row: list[float], query: list[float]) -> tuple[int, int, int]:
    dot = sum(Fraction(x) * Fraction(y) for x, y in zip(row, query, strict=True)) * 2**UNIT
    nx = sum(Fraction(x) ** 2 for x in row) * 2**UNIT
    nq = sum(Fraction(y) ** 2 for y in query) * 2**UNIT
    if dot.denominator != 1 or nx.denominator != 1 or nq.denominator != 1:
        raise ValueError("a product finer than 2^-2148")
    return int(dot), int(nx), int(nq)


def cosine(row: list[float], query: list[float]) -> float:
    dot, nx, nq = cosine_parts(row, query)
    if dot == 0:
        return 1.0
    p = nx * nq
    whole, rest = divmod(dot * dot * 4**K, p)
    root = math.isqrt(whole)
    exact = rest == 0 and root * root == whole
    floor = 2**K + root if dot < 0 else 2**K - root - (not exact)
    value = Fraction(floor, 2**K) if exact else Fraction(2 * floor + 1, 2 ** (K + 1))
    return float(value)


def distance(metric: int, row: list[float], query: list[float]) -> Fraction:
    pairs = [(Fraction(x), Fraction(y)) for x, y in zip(row, query, strict=True)]
    if metric == L2SQ:
        return sum((x - y) ** 2 for x, y in pairs)
    if metric == NEG_IP:
        return -sum(x * y for x, y in pairs)
    return sum(abs(x - y) for x, y in pairs)


def cosine_sign(a: list[float], b: list[float], query: list[float]) -> int:
    """The sign of distance(a) - distance(b): compares D / sqrt(Nx), larger is closer."""
    da, na, _ = cosine_parts(a, query)
    db, nb, _ = cosine_parts(b, query)
    ta, tb = Fraction(da * abs(da), na), Fraction(db * abs(db), nb)
    return (ta < tb) - (ta > tb)


def sign(a: Fraction, b: Fraction) -> int:
    return (a > b) - (a < b)


def main() -> None:
    rng = random.Random(1806)  # noqa: S311 - a fixed seed keeps the cases reproducible; nothing here is secret
    coords: list[int] = []
    groups: list[str] = []
    rows: list[str] = []
    fixed = [
        # u_vec_product_underflow: the dot product 2^-1126, and a zero row against the same query.
        ([A, 2.0**-511], [[A, -float.fromhex("0x1.0000000000002p-511")], [0.0, 0.0]]),
        # u_vec_distance_overflow
        ([0.0], [[2e200], [1e200]]),
        ([-MAX], [[MAX], [-MAX / 2]]),
        ([MAX, MAX], [[MAX, MAX], [MAX, -MAX], [-MAX, MAX], [MAX / 2, MAX]]),
        ([5e-324, 5e-324], [[5e-324, 0.0], [5e-324, 5e-324], [-5e-324, 5e-324]]),
    ]
    sets = list(fixed)
    for _ in range(GROUPS):
        n = rng.randint(1, DIMS_MAX)
        low, high = sorted((rng.randint(-1074, 1023), rng.randint(-1074, 1023)))
        query = nonzero(rng, n, low, high)
        sets.append((query, [related(rng, query, low, high) for _ in range(ROWS)]))
    for query, members in sets:
        n = len(query)
        groups.append(f"{{{len(coords)}, {len(rows)}, {len(members)}, {n}}},")
        coords.extend(bits_of(x) for x in query)
        for i, row in enumerate(members):
            start = len(coords)
            coords.extend(bits_of(x) for x in row)
            want = []
            order = []
            for metric in (1, 2, 3, 4):
                cosine_ok = any(x != 0 for x in row)
                if metric == COSINE:
                    want.append(bits_of(cosine(row, query)) if cosine_ok else 0)
                    prev_ok = i > 0 and any(x != 0 for x in members[i - 1])
                    order.append(cosine_sign(row, members[i - 1], query) if cosine_ok and prev_ok else 9)
                else:
                    want.append(bits_of(rounded(distance(metric, row, query))))
                    order.append(
                        sign(distance(metric, row, query), distance(metric, members[i - 1], query)) if i else 9
                    )
            rows.append(
                f"{{{start}, {{{', '.join(f'0x{w:016X}ull' for w in want)}}}, {{{', '.join(map(str, order))}}}}},"
            )
    lines = ["/* Generated by vec_cases.py from Python's exact integers; do not edit. */", "#define VEC_COORDS \\"]
    for i in range(0, len(coords), 4):
        lines.append("    " + ", ".join(f"0x{c:016X}ull" for c in coords[i : i + 4]) + ", \\")
    lines.append("")
    lines.append("#define VEC_GROUPS \\")
    lines += ["    " + g + " \\" for g in groups]
    lines.append("")
    lines.append("#define VEC_ROWS \\")
    lines += ["    " + r + " \\" for r in rows]
    lines.append("")
    Path(__file__).with_name("vec_cases.inc").write_text("\n".join(lines), newline="\n")


if __name__ == "__main__":
    main()
