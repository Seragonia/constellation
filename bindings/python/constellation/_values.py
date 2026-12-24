"""Value records (bindings/common/cn_record.h) to Python objects and back, for the types the extension does not
convert itself. A value Python cannot hold exactly comes back as a plain record type (Temporal, Duration), never
rounded."""

import datetime as dt
import decimal
import struct
import sys
import uuid
from typing import NamedTuple

NULL, BOOL, INT64, FLOAT64, DECIMAL, STRING, BYTES = 1, 2, 3, 4, 5, 6, 7
DATE, LOCAL_TIME, TIME, LOCAL_DATETIME, DATETIME, DURATION, UUID, VECTOR = 8, 9, 10, 11, 12, 13, 14, 15
NODE, RELATIONSHIP, PATH, LIST, SET, MAP, RDF_TERM, RDF_TRIPLE, UNBOUND = 16, 17, 18, 19, 20, 21, 22, 23, 24
CONTAINERS = frozenset({PATH, LIST, SET, MAP, RDF_TRIPLE})
LARGE = 1

_EPOCH = dt.date(1970, 1, 1).toordinal()
_DAY_SECONDS = 86_400
_DAY_NS = _DAY_SECONDS * 1_000_000_000
_VECTOR_FORMATS = {1: "e", 2: "f", 3: "d", 4: "b"}
_INT64 = range(-(2**63), 2**63)


class Temporal(NamedTuple):
    """A date or time Python's datetime cannot hold exactly (year range, nanoseconds, unknown zone)."""

    type: int
    days: int
    nanos: int
    offset_seconds: int = 0
    zone: str = ""


class Duration(NamedTuple):
    months: int
    days: int
    seconds: int
    nanos: int


class Node(NamedTuple):
    graph: int
    id: int


class Relationship(NamedTuple):
    graph: int
    id: int
    start: int
    end: int
    type_key: int = 0  # the engine's key for the type, which Batch.labels and Batch.properties need


class RdfTerm(NamedTuple):
    kind: int  # 1 IRI, 2 blank node, 3 literal
    lexical: str
    datatype: str = ""
    language: str = ""
    direction: int = 0


class Vector(NamedTuple):
    element: int  # 1 F16, 2 F32, 3 F64, 4 I8
    dim: int
    data: bytes

    def tolist(self):
        return list(struct.unpack(f"<{self.dim}{_VECTOR_FORMATS[self.element]}", self.data))

    @classmethod
    def of(cls, values, element=2):
        return cls(element, len(values), struct.pack(f"<{len(values)}{_VECTOR_FORMATS[element]}", *values))


class Triple(NamedTuple):
    subject: object
    predicate: object
    object: object


RECORDS = (Temporal, Duration, Node, Relationship, RdfTerm, Vector, Triple)


class Path(tuple):
    """Alternating nodes and relationships."""


def head(record):
    """(type, flags) of a record."""
    return struct.unpack_from("<II", record)


def _time(nanos, tz=None):
    if nanos % 1000 or not 0 <= nanos < _DAY_NS:
        return None
    seconds, micros = divmod(nanos // 1000, 1_000_000)
    return dt.time(seconds // 3600, seconds // 60 % 60, seconds % 60, micros, tzinfo=tz)


def _date(days):
    ordinal = days + _EPOCH
    return dt.date.fromordinal(ordinal) if 1 <= ordinal <= dt.date.max.toordinal() else None


def _zoned(local, offset, zone):
    try:
        import zoneinfo

        tz = zoneinfo.ZoneInfo(zone)
    except (ImportError, ValueError, KeyError, OSError):
        return None
    for fold in (0, 1):
        value = local.replace(tzinfo=tz, fold=fold)
        if value.utcoffset() == dt.timedelta(seconds=offset):
            return value
    return None


def _temporal(kind, days, nanos, offset, zone):
    tz = dt.timezone(dt.timedelta(seconds=offset)) if -_DAY_SECONDS < offset < _DAY_SECONDS else None
    value = None
    if kind == DATE:
        value = _date(days) if nanos == 0 else None
    elif kind == LOCAL_TIME:
        value = _time(nanos)
    elif kind == TIME:
        value = _time(nanos, tz) if tz else None
    else:
        day, clock = _date(days), _time(nanos)
        if day and clock:
            value = dt.datetime.combine(day, clock)
            if kind == DATETIME:
                value = _zoned(value, offset, zone) if zone else (value.replace(tzinfo=tz) if tz else None)
    return value if value is not None else Temporal(kind, days, nanos, offset, zone)


def decode(record):
    """The Python value of a scalar record (not LARGE, not a container)."""
    kind, flags = head(record)
    if flags & LARGE or kind in CONTAINERS:
        raise ValueError("large values and containers are read through a reader")
    at = 8
    if kind in (NULL, UNBOUND):
        return None
    if kind == BOOL:
        return record[at] != 0
    if kind == INT64:
        return struct.unpack_from("<q", record, at)[0]
    if kind == FLOAT64:
        return struct.unpack_from("<d", record, at)[0]
    if kind in (STRING, BYTES):
        (n,) = struct.unpack_from("<Q", record, at)
        raw = record[at + 8 : at + 8 + n]
        return raw.decode() if kind == STRING else bytes(raw)
    if kind == DECIMAL:
        scale, negative, n = struct.unpack_from("<qBQ", record, at)
        digits = record[at + 17 : at + 17 + n].decode("ascii")
        # Python refuses int() of a digit string above its limit; such a value stays a Decimal.
        limit = sys.get_int_max_str_digits()
        if scale == 0 and (limit == 0 or n <= limit) and int(digits) not in _INT64:
            return -int(digits) if negative else int(digits)
        return decimal.Decimal((negative, tuple(int(c) for c in digits), -scale))
    if DATE <= kind <= DATETIME:
        days, nanos, offset, n = struct.unpack_from("<qqiI", record, at)
        return _temporal(kind, days, nanos, offset, record[at + 24 : at + 24 + n].decode())
    if kind == DURATION:
        return Duration(*struct.unpack_from("<qqqi", record, at))
    if kind == UUID:
        return uuid.UUID(bytes=bytes(record[at : at + 16]))
    if kind == VECTOR:
        element, dim = struct.unpack_from("<II", record, at)
        return Vector(element, dim, bytes(record[at + 8 :]))
    if kind == NODE:
        return Node(*struct.unpack_from("<QQ", record, at))
    if kind == RELATIONSHIP:
        return Relationship(*struct.unpack_from("<QQQQQ", record, at))
    if kind == RDF_TERM:
        term_kind, direction, lexical, datatype, lang = struct.unpack_from("<BBIHH", record, at)
        at += 10
        parts = []
        for n in (lexical, datatype, lang):
            parts.append(record[at : at + n].decode())
            at += n
        return RdfTerm(term_kind, parts[0], parts[1], parts[2], direction)
    raise ValueError(f"unknown value type {kind}")


def _blob(kind, data):
    return struct.pack("<IIQ", kind, 0, len(data)) + data


def _time_nanos(t):
    # pandas.Timestamp carries nanoseconds below the microsecond.
    nanos = ((t.hour * 60 + t.minute) * 60 + t.second) * 1_000_000_000 + t.microsecond * 1000
    return nanos + getattr(t, "nanosecond", 0)


def _fixed_offset(value):
    offset = value.utcoffset()
    if offset is None or offset % dt.timedelta(seconds=1):
        raise TypeError(f"{value!r}: offset must be whole seconds")
    return int(offset.total_seconds())


def _temporal_record(kind, days, nanos, offset=0, zone=""):
    z = zone.encode()
    return struct.pack("<IIqqiI", kind, 0, days, nanos, offset, len(z)) + z


def encode(value):
    """The record of a scalar Python value the extension does not bind itself; TypeError for anything else."""
    if isinstance(value, int):
        return encode(decimal.Decimal(value))
    if isinstance(value, decimal.Decimal):
        sign, digits, exponent = value.as_tuple()
        if not isinstance(exponent, int):
            raise TypeError(f"{value} has no decimal value")
        text = "".join(map(str, digits)).lstrip("0") or "0"
        negative = sign if text != "0" else 0
        return struct.pack("<IIqBQ", DECIMAL, 0, -exponent, negative, len(text)) + text.encode("ascii")
    if isinstance(value, Temporal):
        return _temporal_record(value.type, value.days, value.nanos, value.offset_seconds, value.zone)
    if isinstance(value, dt.datetime):
        days = value.date().toordinal() - _EPOCH
        if value.tzinfo is None:
            return _temporal_record(LOCAL_DATETIME, days, _time_nanos(value))
        # zoneinfo names its zone in key, pytz in zone.
        zone = getattr(value.tzinfo, "key", "") or getattr(value.tzinfo, "zone", "") or ""
        return _temporal_record(DATETIME, days, _time_nanos(value), _fixed_offset(value), zone)
    if isinstance(value, dt.date):
        return _temporal_record(DATE, value.toordinal() - _EPOCH, 0)
    if isinstance(value, dt.time):
        if value.tzinfo is None:
            return _temporal_record(LOCAL_TIME, 0, _time_nanos(value))
        return _temporal_record(TIME, 0, _time_nanos(value), _fixed_offset(value))
    if isinstance(value, Duration):
        # The engine keeps nanos in [0, 1e9); the carry into seconds keeps the value.
        carry, nanos = divmod(value.nanos, 1_000_000_000)
        return struct.pack("<IIqqqi", DURATION, 0, value.months, value.days, value.seconds + carry, nanos)
    if isinstance(value, dt.timedelta):
        nanos = value.microseconds * 1000 + getattr(value, "nanoseconds", 0)
        return struct.pack("<IIqqqi", DURATION, 0, 0, value.days, value.seconds, nanos)
    if isinstance(value, uuid.UUID):
        return struct.pack("<II", UUID, 0) + value.bytes
    if isinstance(value, Vector):
        return struct.pack("<IIII", VECTOR, 0, value.element, value.dim) + value.data
    if isinstance(value, Node):
        return struct.pack("<IIQQ", NODE, 0, *value)
    if isinstance(value, Relationship):
        return struct.pack("<IIQQQQQ", RELATIONSHIP, 0, *value)
    if isinstance(value, RdfTerm):
        parts = [value.lexical.encode(), value.datatype.encode(), value.language.encode()]
        lengths = struct.pack("<BBIHH", value.kind, value.direction, *map(len, parts))
        return struct.pack("<II", RDF_TERM, 0) + lengths + b"".join(parts)
    if isinstance(value, bytearray | memoryview):
        return _blob(BYTES, bytes(value))
    raise TypeError(f"no Constellation type for {type(value).__name__}")
