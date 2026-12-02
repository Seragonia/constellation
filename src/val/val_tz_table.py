"""Writes val_tz_table.bin, the zone table val embeds, from the IANA release in Python's tzdata package (built with
backward, without backzone). Run with that release installed; the version goes into the table.

Layout, little endian: magic "CNTZ", version (8 bytes, NUL padded), u32 names, u32 zones; per name in byte order
u32 text offset, u16 length, u16 zone; per zone u32 first transition, u32 transitions, i32 offset before the first,
then the rule for later times: i32 standard offset, i32 daylight offset (equal when there is no daylight time), and
two 12-byte dates (start of daylight time in standard time, its end in daylight time): u8 kind (1 Mm.w.d, 2 Jn,
3 n), u8 month, u8 week, u8 weekday, u16 day, u16 pad, i32 seconds after midnight; then per transition i64 UTC
seconds and i32 offset after it; then the name texts.
"""

import datetime
import importlib.resources
import itertools
import re
import struct
from pathlib import Path

import tzdata

HEADER = struct.Struct("<4s8sII")
NAME = struct.Struct("<IHH")
ZONE = struct.Struct("<IIiii")
RULE_DATE = struct.Struct("<BBBBHHi")
TRANSITION = struct.Struct("<qi")
NO_DATE = (0, 0, 0, 0, 0, 0, 0)
# val_tz_local reads the offsets 18 hours and one second before a local time and 18 hours after it, so no window that
# long may hold two offset changes.
ONE_CHANGE_WINDOW = 2 * 18 * 3600 + 1
EPOCH = datetime.datetime(1970, 1, 1, tzinfo=datetime.UTC)


def tzif(data: bytes) -> tuple[list[tuple[int, int]], int, str]:
    """The transitions (UTC seconds, offset after), the offset before them and the footer of a TZif v2+ file."""
    counts = struct.unpack(">6I", data[20:44])
    isut, isstd, leap, times, types, chars = counts
    v1_size = times * 5 + types * 6 + chars + leap * 8 + isstd + isut
    body = 44 + v1_size + 44
    isut, isstd, leap, times, types, chars = struct.unpack(">6I", data[44 + v1_size + 20 : 44 + v1_size + 44])
    at = struct.unpack(f">{times}q", data[body : body + 8 * times])
    index = data[body + 8 * times : body + 9 * times]
    info_at = body + 9 * times
    offsets = [struct.unpack(">i", data[info_at + 6 * i : info_at + 6 * i + 4])[0] for i in range(types)]
    end = info_at + 6 * types + chars + leap * 12 + isstd + isut
    footer = data[end:].decode("ascii").strip("\n")
    return [(at[i], offsets[index[i]]) for i in range(times)], offsets[0], footer


def posix_offset(text: str) -> int:
    """POSIX [+-]hh[:mm[:ss]] counts west of UTC; the table keeps east."""
    sign = -1 if text.startswith("-") else 1
    parts = [int(part) for part in text.lstrip("+-").split(":")] + [0, 0]
    return -sign * (parts[0] * 3600 + parts[1] * 60 + parts[2])


def posix_date(text: str) -> tuple[int, ...]:
    date, _, time = text.partition("/")
    seconds = -posix_offset(time) if time else 7200
    if not date.startswith("M"):
        raise ValueError(f"unsupported rule date {text!r}")
    month, week, weekday = (int(part) for part in date[1:].split("."))
    return (1, month, week, weekday, 0, 0, seconds)


NAME_PART = r"(?:<[^>]*>|[A-Za-z]+)"
OFFSET_PART = r"[+-]?\d+(?::\d+){0,2}"


def posix_rule(footer: str) -> tuple:
    match = re.fullmatch(rf"{NAME_PART}({OFFSET_PART})(?:{NAME_PART}({OFFSET_PART})?(?:,([^,]+),([^,]+)))?", footer)
    if match is None:
        raise ValueError(f"unsupported footer {footer!r}")
    standard = posix_offset(match.group(1))
    if match.group(3) is None:
        return standard, standard, NO_DATE, NO_DATE
    daylight = posix_offset(match.group(2)) if match.group(2) else standard + 3600
    return standard, daylight, posix_date(match.group(3)), posix_date(match.group(4))


def rule_day(year: int, date: tuple[int, ...]) -> datetime.date:
    """The day of an Mm.w.d rule date: weekday d (0 Sunday) of week w of month m, week 5 being the last."""
    _, month, week, weekday, _, _, _ = date
    first = datetime.date(year, month, 1)
    day = first + datetime.timedelta(days=(weekday - (first.weekday() + 1)) % 7 + 7 * (week - 1))
    while day.month != month:
        day -= datetime.timedelta(days=7)
    return day


def rule_changes(footer: str, after: int) -> list[int]:
    """The UTC seconds of the footer rule's offset changes in the three years from the one holding `after`, read from
    the rule dates themselves, so two changes close together are both listed."""
    standard, daylight, start, end = posix_rule(footer)
    if standard == daylight:
        return []
    first_year = (EPOCH + datetime.timedelta(seconds=after)).year
    changes = []
    for year in range(first_year, first_year + 3):
        for date, offset in ((start, standard), (end, daylight)):
            local = datetime.datetime.combine(rule_day(year, date), datetime.time(), datetime.UTC)
            changes.append(int((local - EPOCH).total_seconds()) + date[6] - offset)
    return sorted(at for at in changes if at > after)


def check_one_change(name: str, changes: list[tuple[int, int]], before: int, footer: str) -> None:
    previous = ([before] + [offset for _, offset in changes])[: len(changes)]
    times = [at for (at, offset), last in zip(changes, previous, strict=True) if offset != last]
    times += rule_changes(footer, changes[-1][0] if changes else 0)
    for first, second in itertools.pairwise(times):
        if second - first <= ONE_CHANGE_WINDOW:
            raise ValueError(f"{name}: offset changes at {first} and {second} are too close for val_tz_local")


def main() -> None:
    root = importlib.resources.files("tzdata").joinpath("zoneinfo")
    names = sorted(name.strip() for name in importlib.resources.files("tzdata").joinpath("zones").read_text().split())
    names = sorted(names, key=lambda name: name.encode())
    zones: list[bytes] = []
    zone_of: dict[bytes, int] = {}
    name_rows = []
    for name in names:
        data = root.joinpath(*name.split("/")).read_bytes()
        name_rows.append((name, zone_of.setdefault(data, len(zone_of))))
        if len(zones) < len(zone_of):
            zones.append(data)
            check_one_change(name, *tzif(data))
    version = tzdata.IANA_VERSION.encode()
    out = bytearray(HEADER.pack(b"CNTZ", version, len(names), len(zones)))
    names_size = NAME.size * len(names)
    zones_size = (ZONE.size + 2 * RULE_DATE.size) * len(zones)
    transitions = bytearray()
    zone_rows = bytearray()
    first = 0
    for data in zones:
        changes, before, footer = tzif(data)
        standard, daylight, start, end = posix_rule(footer)
        zone_rows += ZONE.pack(first, len(changes), before, standard, daylight)
        zone_rows += RULE_DATE.pack(*start) + RULE_DATE.pack(*end)
        for change in changes:
            transitions += TRANSITION.pack(*change)
        first += len(changes)
    texts = bytearray()
    text_base = HEADER.size + names_size + zones_size + len(transitions)
    for name, zone in name_rows:
        out += NAME.pack(text_base + len(texts), len(name), zone)
        texts += name.encode()
    out += zone_rows + transitions + texts
    Path(__file__).with_name("val_tz_table.bin").write_bytes(bytes(out))


if __name__ == "__main__":
    main()
