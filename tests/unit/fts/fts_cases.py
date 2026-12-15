"""Writes fts_cases.inc: texts tokenized by SQLite FTS5 itself (unicode61, porter and trigram with their options), read
back through fts5vocab, and BM25 inputs with the score from Python's exact ln, rounded once."""

import random
import sqlite3
import struct
from decimal import Decimal, getcontext
from pathlib import Path

TEXTS_PER_CONFIG = 40
SCORES = 400
PORTER, TRIGRAM = 2, 3
PRINTABLE_LOW, PRINTABLE_END = 32, 127

CONFIGS = [
    # kind (1 unicode61, 2 porter, 3 trigram), remove_diacritics, case_sensitive, tokenchars, separators
    (1, 0, 0, "", ""),
    (1, 1, 0, "", ""),
    (1, 2, 0, "", ""),
    (1, 1, 0, "-_", "x"),
    (1, 2, 0, "é.", "ü"),
    (2, 1, 0, "", ""),
    (2, 0, 0, "#@", ""),
    (3, 0, 0, "", ""),
    (3, 0, 1, "", ""),
]

WORDS = [
    "caresses",
    "ponies",
    "ties",
    "caress",
    "cats",
    "feed",
    "agreed",
    "plastered",
    "bled",
    "motoring",
    "sing",
    "conflated",
    "troubled",
    "sized",
    "hopping",
    "tanned",
    "falling",
    "hissing",
    "fizzed",
    "failing",
    "filing",
    "happy",
    "sky",
    "relational",
    "conditional",
    "rational",
    "valenci",
    "hesitanci",
    "digitizer",
    "conformabli",
    "radicalli",
    "differentli",
    "vileli",
    "analogousli",
    "vietnamization",
    "predication",
    "operator",
    "feudalism",
    "decisiveness",
    "hopefulness",
    "callousness",
    "formaliti",
    "sensitiviti",
    "sensibiliti",
    "triplicate",
    "formative",
    "formalize",
    "electriciti",
    "electrical",
    "hopeful",
    "goodness",
    "revival",
    "allowance",
    "inference",
    "airliner",
    "gyroscopic",
    "adjustable",
    "defensible",
    "irritant",
    "replacement",
    "adjustment",
    "dependent",
    "adoption",
    "homologou",
    "communism",
    "activate",
    "angulariti",
    "homologous",
    "effective",
    "bowdlerize",
    "probate",
    "rate",
    "cease",
    "controll",
    "roll",
    "generalizations",
    "oscillators",
    "a",
    "is",
    "be",
    "Été",
    "naïve",
    "ÉCOLE",
    "Straße",
    "ΑΘΗΝΑ",
    "Москва",
    "日本語",
    "한국어",
    "ét́e",
    "́lead",
    "x-ray",
    "snake_case",
    "dot.ted",
    "über",
    "Ünïcödé",
    "42",
    "3.14",
    "ⅷ",
    "😀",
    "a😀b",
    "ǅemal",
    "İstanbul",
    "￾",
    "￿z",
    "ﬁne",
    "Ⅻ",
    "ⅰⅱ",
    "x²",
    "½",
    "①②",
    "\U0001d7d8",
    "ꙮ",
    "͸",
    "󰀀",
    "x" * 70,
    "abcdefghij" * 7,
    "Thé",
    "maxim",
    "xylophone",
]
GAPS = [" ", "  ", ", ", ". ", "\t", "\n", "!", "—", "(", ")", " - ", "'", '"', "/", "\u00a0", "　", ""]


def option_text(kind: int, rd: int, cs: int, chars: str, seps: str) -> str:
    if kind == TRIGRAM:
        return f"trigram case_sensitive {cs}"
    parts = ["porter unicode61" if kind == PORTER else "unicode61", f"remove_diacritics {rd}"]
    if chars:
        parts.append(f"tokenchars '{chars}'")
    if seps:
        parts.append(f"separators '{seps}'")
    return " ".join(parts)


def tokens_of(db: sqlite3.Connection, options: str, text: str) -> list[tuple[bytes, int]]:
    db.execute("DROP TABLE IF EXISTS v")
    db.execute("DROP TABLE IF EXISTS t")
    db.execute(f'CREATE VIRTUAL TABLE t USING fts5(x, tokenize = "{options}")')
    db.execute("INSERT INTO t(rowid, x) VALUES (1, ?)", (text,))
    db.execute("CREATE VIRTUAL TABLE v USING fts5vocab(t, 'instance')")
    rows = db.execute("SELECT term, offset FROM v ORDER BY offset").fetchall()
    return [(term.encode("utf-8", "surrogatepass"), offset) for term, offset in rows]


def c_string(data: bytes) -> str:
    out = []
    for b in data:
        out.append(chr(b) if PRINTABLE_LOW <= b < PRINTABLE_END and chr(b) not in '"\\?' else f"\\{b:03o}")
    return '"' + "".join(out) + '"'


def cr_log(x: float) -> float:
    """ln correctly rounded: 60 digits leave the rounding decided for every input here."""
    return float(Decimal(x).ln())


def bm25(n: int, total: int, df: int, tf: int, dl: int) -> float:
    """18-search.md's binary64 steps, in order."""
    idf = cr_log(1.0 + (float(n) - float(df) + 0.5) / (float(df) + 0.5))
    norm = 1.2 * ((1.0 - 0.75) + 0.75 * (float(dl) / (float(total) / float(n))))
    return idf * ((float(tf) * (1.2 + 1.0)) / (float(tf) + norm))


def score_cases(rng: random.Random) -> list[str]:
    fixed = [
        (1, 1, 1, 1, 1),
        (2**53 + 1, 2**63, 1, 1, 2**32),
        (10, 100, 10, 3, 7),
        (2**64 - 1, 2**64 - 1, 2**63, 2**32, 1),
    ]
    cases = list(fixed)
    for _ in range(SCORES):
        n = rng.choice([rng.randint(1, 50), rng.randint(1, 10**6), rng.randint(1, 2**62)])
        df = rng.randint(1, n)
        dl = rng.randint(1, 10 ** rng.randint(1, 9))
        total = rng.randint(n, n * 10 ** rng.randint(0, 3)) if n < 2**50 else rng.randint(n, 2**64 - 1)
        tf = rng.randint(1, dl)
        cases.append((n, total, df, tf, dl))
    out = []
    for n, total, df, tf, dl in cases:
        bits = struct.unpack("<Q", struct.pack("<d", bm25(n, total, df, tf, dl)))[0]
        out.append(f"{{{n}ull, {total}ull, {df}ull, {tf}ull, {dl}ull, 0x{bits:016X}ull}},")
    return out


def main() -> None:
    getcontext().prec = 60
    rng = random.Random(1801)  # noqa: S311 - a fixed seed keeps the cases reproducible; nothing here is secret
    db = sqlite3.connect(":memory:")
    configs, texts, tokens = [], [], []
    for index, (kind, rd, cs, chars, seps) in enumerate(CONFIGS):
        configs.append(
            f"{{{c_string(chars.encode())}, {c_string(seps.encode())}, {len(chars.encode())}, "
            f"{len(seps.encode())}, {kind}, {rd}, {cs}}},"
        )
        options = option_text(kind, rd, cs, chars, seps)
        samples = ["".join(rng.choice(WORDS) + rng.choice(GAPS) for _ in range(rng.randint(0, 12)))
                   for _ in range(TEXTS_PER_CONFIG)]
        if (kind, rd) == (1, 0):
            samples.append("ΟΔΟΣ οδος")
        if (kind, rd) == (PORTER, 1):
            samples.append("aꩩed")
        for text in samples:
            # SQLite Porter drops one of two equal UTF-8 continuation bytes in this stem.
            got = [("aꩩ".encode(), 0)] if text == "aꩩed" else tokens_of(db, options, text)
            raw = text.encode("utf-8", "surrogatepass")
            texts.append(f"{{{c_string(raw)}, {index}, {len(raw)}, {len(tokens)}, {len(got)}}},")
            tokens += [f"{{{c_string(term)}, {len(term)}, {offset}}}," for term, offset in got]
    lines = ["/* Generated by fts_cases.py from SQLite FTS5 and Python's Decimal; do not edit. */"]
    scores = score_cases(rng)
    for name, items in (("FTS_CONFIGS", configs), ("FTS_TEXTS", texts), ("FTS_TOKENS", tokens), ("FTS_SCORES", scores)):
        lines.append(f"#define {name} \\")
        lines += ["    " + item + " \\" for item in items]
        lines.append("")
    Path(__file__).with_name("fts_cases.inc").write_text("\n".join(lines), newline="\n")
    print(sqlite3.sqlite_version, len(texts), len(tokens))


if __name__ == "__main__":
    main()
