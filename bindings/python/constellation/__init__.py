"""Constellation, an embedded graph database.

The engine's memory limit covers the engine; it does not cover Python objects, pandas or Arrow memory once released to
the consumer. The binding always opens with the engine scope (CN_LIMIT_ENGINE). Importing this package opens nothing
and starts no thread.
"""

import decimal
import io
import os

from . import _constellation as _c
from ._values import BYTES as _BYTES
from ._values import (
    CONTAINERS,
    LARGE,
    RECORDS,
    Duration,
    Node,
    Path,
    RdfTerm,
    Relationship,
    Temporal,
    Triple,
    Vector,
    decode,
    encode,
    head,
)
from ._values import DECIMAL as _DECIMAL
from ._values import LOCAL_DATETIME as _LOCAL_DATETIME
from ._values import STRING as _STRING

__all__ = [
    "Batch",
    "Connection",
    "Database",
    "Duration",
    "Error",
    "Node",
    "Path",
    "RdfTerm",
    "Relationship",
    "Result",
    "Statement",
    "Temporal",
    "Triple",
    "ValueReader",
    "ValueTooLargeError",
    "ValueWriter",
    "Vector",
    "open",
    "version",
]

ERR_LOCKED = 101
ERR_ALREADY_OPEN = 102
ERR_RUNTIME_MISMATCH = 103
ERR_NOT_LOCAL = 104
ERR_FS_UNVERIFIED = 105
ERR_SECTOR_SIZE = 106
ERR_UNSUPPORTED_DEVICE = 107
ERR_FORMAT_VERSION = 108
ERR_FORMAT_FEATURE = 109
ERR_CORRUPT_ROOT = 110
ERR_CORRUPT_LOG = 111
ERR_CORRUPT_PAGE = 112
ERR_CORRUPT_TRUNCATED = 113
ERR_RECOVERY_REQUIRED = 114
ERR_LIMIT_TOO_SMALL = 115
ERR_OS_COMMIT = 116
ERR_NO_ENTROPY = 117
ERR_IO = 118
ERR_FILE_EXISTS = 119
ERR_MEMORY_LIMIT = 201
ERR_TEMP_FULL = 202
ERR_CORRUPT_TEMP = 203
ERR_DISK_FULL = 204
ERR_BUSY = 205
ERR_RESULT_CREDIT = 206
ERR_CATALOG_FULL = 207
ERR_ID_SPACE = 208
ERR_CONFLICT = 301
ERR_SERIALIZATION = 302
ERR_TXN_ABORTED = 303
ERR_SNAPSHOT_EXPIRED = 304
COMMIT_UNKNOWN = 305
ERR_IO_HALTED = 306
ERR_FOREIGN_TOKEN = 307
ERR_SYNTAX = 401
ERR_SEMANTIC = 402
ERR_TYPE = 403
ERR_ARGUMENT = 404
ERR_CONSTRAINT = 405
ERR_ENTITY_NOT_FOUND = 406
ERR_UNSUPPORTED = 407
ERR_UNKNOWN_ZONE = 408
ERR_INDEX_VERSION = 409
ERR_JOB_VERSION = 410
ERR_CANCELLED = 411
ERR_FILE_ACCESS_DENIED = 412
ERR_HANDLE_CLOSED = 501
ERR_MISUSE = 502
ERR_FORKED = 503
ERR_BUSY_CONNECTION = 504
ERR_ARROW_SCHEMA = 505
ERR_TYPE_UNREPRESENTABLE = 506
ERR_NOT_ALLOWED = 507
ERR_IMPORT_CORRUPT = 601
ERR_IMPORT_LIMIT = 602
ERR_EXPORT_LOSSY = 603
ERR_UNSUPPORTED_RDF12 = 604
ERR_INTERNAL = 901

_BIND_REASONS = {
    ERR_UNSUPPORTED: "a node, relationship or path cannot be a parameter",
    ERR_UNKNOWN_ZONE: "the engine does not know the time zone of the value",
}

CODE_NAMES = {v: "CN_" + k for k, v in dict(globals()).items() if k.startswith(("ERR_", "COMMIT_UNKNOWN"))}

OPEN_READ_ONLY, OPEN_CREATE, OPEN_MUST_EXIST, OPEN_REQUIRE_SERIALIZABLE = 0x01, 0x02, 0x04, 0x08
OPEN_ALLOW_UNVERIFIED_FS, OPEN_ACCEPT_LOG_LOSS, OPEN_IMAGE_ONLY = 0x10, 0x20, 0x40
FS_NONE, FS_GRANTED_ONLY, FS_ALL = 0, 1, 2
OPENCYPHER, GQL, GREMLIN, SPARQL, GRAPHQL = 1, 2, 4, 5, 6
CONN_READ_ONLY, CONN_TEMPLATES_ONLY = 1, 2
CHECK_PAGES, CHECK_FULL = 1, 2
OPT_RESULT_CREDIT_BYTES, OPT_PRIORITY, OPT_TIMEOUT_MS, OPT_EXPLAIN_GRANT_BYTES = 1, 2, 3, 4
OPT_GRAPHQL_OPERATION = 1  # set to a str
ARROW_ERROR, ARROW_REFERENCE, ARROW_HOST = 0, 1, 2
(
    SCALAR,
    LARGE_SCALAR,
    LIST_BEGIN,
    LIST_END,
    MAP_BEGIN,
    MAP_KEY,
    MAP_END,
    PATH_BEGIN,
    PATH_NODE,
    PATH_REL,
    PATH_END,
    END,
    TRIPLE_BEGIN,
    TRIPLE_END,
) = range(1, 15)
_INT64_MIN, _INT64_MAX = -(2**63), 2**63 - 1
_DAY_NS = 86_400 * 1_000_000_000
_UINT64_MAX = 2**64 - 1  # a streamed value's length: unknown, ended by end()
_EVENTS_PER_READ = 16  # the extension reads at most this many events per call
KIND_NAMES = ("", "database", "connection", "statement", "builder", "result", "batch", "lob", "reader", "writer")


class Error(Exception):
    """An engine error with its code, detail, phase, position (None when unknown) and diagnostics."""

    def __init__(
        self,
        message="",
        *,
        code=0,
        detail=0,
        phase=0,
        position=None,
        retryable=False,
        language_code="",
        kind=0,
        name="",
        suggestions=(),
        token=None,
    ):
        label = CODE_NAMES.get(code, f"CN_ERROR_{code}")
        super().__init__(f"{label}: {message}" if message else label)
        self.code = code
        self.detail = detail
        self.phase = phase
        self.position = position
        self.retryable = retryable
        self.language_code = language_code
        self.kind = kind
        self.name = name
        self.suggestions = tuple(suggestions)
        self.token = token


class ValueTooLargeError(ValueError):
    """A value above max_bytes; read it with Batch.open or Batch.reader."""


def version():
    return _c.version()


def _plain(value):
    """An array or numpy scalar as its tolist() value, except datetime64 and timedelta64 in nanoseconds, whose tolist()
    is an int: they keep their type."""
    if not (hasattr(value, "__array_interface__") and hasattr(value, "tolist")):
        return value
    if value.dtype.kind in "Mm" and value.dtype.str.endswith("[ns]"):
        return _from_nanos(value.astype("int64").tolist(), value.dtype.kind == "M")
    return value.tolist()


def _from_nanos(item, stamp):
    if isinstance(item, list):
        return [_from_nanos(one, stamp) for one in item]
    if item == _INT64_MIN:  # NaT
        return None
    if stamp:
        return Temporal(_LOCAL_DATETIME, *divmod(item, _DAY_NS))
    return Duration(0, 0, *divmod(item, 1_000_000_000))


class _Closing:
    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


class Database(_c.Database, _Closing):
    """A database; close() is safe twice, from any thread and before its children."""

    def add_template(self, name, text, language=OPENCYPHER):
        self._add_template(name, language, text)

    def grant(self, directory, *, read=True, write=False):
        self._grant(os.fspath(directory), (1 if read else 0) | (2 if write else 0))

    def commit_outcome(self, token):
        """(outcome, csn) of a transaction token: 1 committed, 2 not committed, 3 in progress, 4 expired."""
        return self._commit_outcome(token)

    def read_events(self):
        """(events, lost): every pending event as (version, kind, outcome, source, exec_id, time_ns, counters)."""
        events, lost = [], 0
        while True:
            chunk, chunk_lost = self._read_events()
            events += chunk
            lost += chunk_lost
            if len(chunk) < _EVENTS_PER_READ:
                return events, lost

    def memory_stats(self):
        names = (
            "scope limit arena_bytes arena_committed engine_peak image_bytes stack_bytes cache_bytes result_bytes "
            "statement_bytes reserve_bytes commit_failures admissions_waiting "
            "process_private_bytes process_peak_bytes temp_bytes temp_max_bytes oldest_view_age_ms "
            "oldest_view_held_bytes oldest_txn_age_ms durable_pins"
        )
        return dict(zip(names.split(), self._stats(0), strict=True))

    def health(self):
        return dict(zip(("halted", "check_state", "check_problems", "corruption_page"), self._stats(1), strict=True))

    def recovery_info(self):
        names = (
            "slot_used batches txns tail_blocks unreadable_blocks dropped_from_block corruption_page slots_repaired "
            "repair_pending lost_acknowledged log_ignored"
        )
        return dict(zip(names.split(), self._stats(2), strict=True))

    def open_handles(self):
        return {KIND_NAMES[k]: n for k, n in enumerate(self._open_handles()) if 0 < k < len(KIND_NAMES)}


def open(
    path=None,
    *,
    flags=0,
    read_only=False,
    create=False,
    must_exist=False,
    memory_limit=0,
    threads=0,
    temp_dir=None,
    temp_max_bytes=0,
    max_file_bytes=0,
    log_bytes=0,
    accept_log_loss_block=0,
    page_size=0,
    file_access=FS_NONE,
    busy_timeout_ms=0,
    max_snapshot_age_ms=0,
    max_txn_age_ms=0,
    durability=0,
):
    """Opens a database file; None or ":memory:" opens a private in-memory database. Zero means the default."""
    flags |= (OPEN_READ_ONLY if read_only else 0) | (OPEN_CREATE if create else 0)
    flags |= OPEN_MUST_EXIST if must_exist else 0
    options = (
        flags,
        memory_limit,
        threads,
        temp_max_bytes,
        max_file_bytes,
        log_bytes,
        accept_log_loss_block,
        page_size,
        file_access,
        busy_timeout_ms,
        max_snapshot_age_ms,
        max_txn_age_ms,
        durability,
    )
    paths = [None if p is None else os.fspath(p) for p in (path, temp_dir)]
    return _c._open(*paths, options)


class Connection(_c.Connection, _Closing):
    """One call at a time; cancel() from another thread or Ctrl+C stops the call that is running."""

    def prepare(self, text, language=OPENCYPHER, *, explain=False, profile=False):
        return self._prepare(text, language, (1 if explain else 0) | (2 if profile else 0))

    def execute(self, text, params=None):
        """Prepares, binds and executes; closing the result closes its statement."""
        stmt = self.prepare(text)
        try:
            result = stmt.execute(params)
        except BaseException:
            stmt.close()
            raise
        result._owner = stmt
        return result

    def begin(self, *, read_only=False, serializable=False):
        self._begin((1 if read_only else 0) | (2 if serializable else 0))

    def progress(self):
        names = "state rows pages_read temp_bytes_written elapsed_us units_done units_total cancel_pending"
        return dict(zip(names.split(), self._progress(), strict=True))

    def check(self, level=CHECK_PAGES):
        return self._catalog(0, level)

    def grammar(self, language=OPENCYPHER):
        return self._catalog(1, language)

    def templates(self):
        return self._catalog(2, 0)


class Statement(_c.Statement, _Closing):
    def bind(self, name, value):
        """Binds by Python type: int (int64, else decimal), float, str, bytes, None, bool, Decimal, the datetime
        types, uuid.UUID, the value types of this package, list, tuple, array, and dict with str keys."""
        value = _plain(value)
        try:
            if self._bind(name, value):
                return
            if isinstance(value, list | tuple | dict) and not isinstance(value, RECORDS):
                with self.bind_writer(name) as writer:
                    writer.value(value)
            else:
                self._bind_record(name, encode(value))
        except Error as error:
            # The engine's bind calls return a code only, so the reason is told here.
            if not error.name:
                error.name = name
                detail = _BIND_REASONS.get(error.code) or str(error).partition(": ")[2]
                if error.code == ERR_ARGUMENT and name not in self.param_names():
                    detail = "the statement has no such parameter"
                label = CODE_NAMES.get(error.code, f"CN_ERROR_{error.code}")
                error.args = (f"{label}: parameter {name!r}{': ' + detail if detail else ''}",)
            raise

    def bind_text(self, name, type_code, text):
        """Text parsed by the engine as that type, never guessed."""
        self._bind_text(name, type_code, text)

    def bind_stream(self, name, fileobj, type_code=_STRING, chunk=1 << 16):
        """Binds a string (UTF-8 bytes) or bytes value of any length read from a binary file object."""
        with self.bind_writer(name) as writer:
            writer._large(type_code, _UINT64_MAX)
            while data := fileobj.read(chunk):
                writer.write(bytes(data))
            writer.end()

    def execute(self, params=None):
        for name, value in (params or {}).items():
            self.bind(name, value)
        return self._execute()


class Result(_c.Result, _Closing):
    """An iterator of batches. A held batch counts against the statement's credit: release it when done. Arrow arrays
    are copied into host memory (ARROW_HOST), so pa.table(result) may keep all of them."""

    arrow_large_values = ARROW_HOST
    _owner = None
    _pending = ()
    _width = 0

    @property
    def columns(self):
        return [name for name, _ in self._columns()]

    @property
    def column_types(self):
        return [kind for _, kind in self._columns()]

    def __iter__(self):
        return self

    def __next__(self):
        batch = self.next_batch()
        if batch is None:
            raise StopIteration
        return batch

    def next_batch(self):
        """The next batch, or None at the end. Refused while rows that fetchmany read ahead are left."""
        self._no_pending()
        return self._next_batch()

    def _no_pending(self):
        # A batch cannot start inside the batch those rows came from, so the rows are fetched first.
        if self._pending:
            raise Error("rows read ahead by fetchmany are left; fetch them first", code=ERR_MISUSE)

    def _next_batch(self):
        batch = super().next_batch()
        if batch is not None:
            if not self._width:
                self._width = len(self._columns())
            batch.width = self._width
        return batch

    def fetchmany(self, size=1024):
        """Up to size rows as tuples; each batch is released once read."""
        rows = list(self._pending[:size])
        self._pending = self._pending[size:]
        while len(rows) < size:
            batch = self._next_batch()
            if batch is None:
                break
            with batch:
                more = batch.fetch()
            need = size - len(rows)
            rows += more[:need]
            self._pending = more[need:]
        return rows

    def fetchone(self):
        """The next row as a tuple, or None at the end."""
        rows = self.fetchmany(1)
        return rows[0] if rows else None

    def fetchall(self, max_rows=10_000):
        """Every row, refusing more than max_rows (None: no bound)."""
        rows = self.fetchmany(max_rows + 1 if max_rows is not None else 1 << 62)
        if max_rows is not None and len(rows) > max_rows:
            raise ValueTooLargeError(f"more than {max_rows} rows; pass a larger max_rows or iterate")
        return rows

    def summary(self):
        names = (
            "rows nodes_created nodes_deleted relationships_created relationships_deleted properties_set labels_added "
            "labels_removed triples_added triples_removed compile_us execute_us commit_us csn"
        )
        return dict(zip(names.split(), self._summary(), strict=True))

    def __arrow_c_stream__(self, requested_schema=None):
        self._no_pending()
        return self._arrow_stream(self.arrow_large_values)

    def close(self):
        super().close()
        if self._owner is not None:
            self._owner.close()


class LobFile(io.RawIOBase):
    """A large value as a read-only binary file."""

    def __init__(self, lob):
        super().__init__()
        self._lob = lob
        self._pos = 0

    def readable(self):
        return True

    def seekable(self):
        return True

    def readinto(self, buffer):
        view = memoryview(buffer).cast("B")
        data = self._lob.read_at(self._pos, len(view))
        view[: len(data)] = data
        self._pos += len(data)
        return len(data)

    def seek(self, offset, whence=io.SEEK_SET):
        base = (0, self._pos, self._lob.size())[whence]
        if base + offset < 0:
            raise ValueError("negative position")
        self._pos = base + offset
        return self._pos

    def tell(self):
        return self._pos

    def size(self):
        return self._lob.size()

    def close(self):
        self._lob.close()
        super().close()


class Lob(_c.Lob, _Closing):
    pass


def _large(lob, kind, budget):
    with lob:
        size = lob.size()
        if size > budget:
            raise ValueTooLargeError(f"value of {size} bytes is above max_bytes")
        data = lob.read_at(0, size)
    if kind == _STRING:
        return data.decode()
    if kind == _BYTES:
        return data
    if kind == _DECIMAL:
        # The lob holds the decimal's text. Without a point or an exponent its scale is 0, and a small cell returns such
        # a value as int.
        text = data.decode("ascii")
        value = decimal.Decimal(text)
        return value if "." in text or "E" in text else int(value)
    raise Error("large value has no Python object; read it with open()", code=ERR_TYPE_UNREPRESENTABLE)


class Batch(_c.Batch, _Closing):
    """Rows of one batch; readable until released, also after its result and statement close."""

    def __len__(self):
        return self._rows()

    @property
    def rows(self):
        return self._rows()

    def value(self, col, row, max_bytes=1 << 20):
        cell = self._cell(col, row)
        if type(cell) is not tuple:
            return cell
        kind, flags = head(cell[0])
        if kind in CONTAINERS:
            with self._reader(col, row) as reader:
                return reader.build(max_bytes)
        if flags & LARGE:
            return _large(self._lob(col, row), kind, max_bytes)
        return decode(cell[0])

    def fetch(self):
        """Every row as a tuple."""
        return [tuple(self.value(c, r) for c in range(self.width)) for r in range(self._rows())]

    def open(self, col, row):
        """A string or bytes value of any size as a binary file."""
        return LobFile(self._lob(col, row))

    def reader(self, col, row):
        return self._reader(col, row)

    def _element(self, element, part, key=None):
        with super()._element(encode(element), part, key) as reader:
            return reader.build(1 << 20)

    def labels(self, element):
        """A node's labels, or a relationship's type as a one-item list."""
        return self._element(element, 1)

    def properties(self, element):
        return self._element(element, 2)

    def property(self, element, key):
        """One property; None when absent."""
        return self._element(element, 3, key)


class LargeValue:
    """A large scalar or map key met by a ValueReader; open() reads it."""

    def __init__(self, reader, kind):
        self._reader = reader
        self.type = kind

    def open(self):
        return LobFile(self._reader._lob())


class ValueReader(_c.ValueReader, _Closing):
    """Iterates (event, value) over one value of any size and depth; value is None, a Python value, or LargeValue."""

    def __iter__(self):
        return self

    def __next__(self):
        item = self._next()
        if item is None:
            raise StopIteration
        event, value = item
        if type(value) is tuple:
            kind, flags = head(value[0])
            # A container's begin event carries its type and count, which the following events give anyway.
            value = None if kind in CONTAINERS else LargeValue(self, kind) if flags & LARGE else decode(value[0])
        return event, value

    def build(self, max_bytes=1 << 20):
        """The whole value as Python objects, within max_bytes of string and bytes data."""
        stack, root, budget = [], None, max_bytes
        for event, item in self:
            if event == END:
                break
            if event in (LIST_BEGIN, MAP_BEGIN, PATH_BEGIN, TRIPLE_BEGIN):
                stack.append([event, {} if event == MAP_BEGIN else [], _NO_KEY])
                continue
            value = _large(self._lob(), item.type, budget) if isinstance(item, LargeValue) else item
            if isinstance(value, str | bytes):
                budget -= len(value)
                if budget < 0:
                    raise ValueTooLargeError(f"value is above {max_bytes} bytes")
            if event in (LIST_END, MAP_END, PATH_END, TRIPLE_END):
                begun, items, _ = stack.pop()
                value = Path(items) if begun == PATH_BEGIN else Triple(*items) if begun == TRIPLE_BEGIN else items
            if not stack:
                root = value
            elif event == MAP_KEY or (isinstance(stack[-1][1], dict) and stack[-1][2] is _NO_KEY):
                # A Gremlin map key that is a list or a map comes as the container itself, in the key's place.
                stack[-1][2] = _hashable(value)
            elif isinstance(stack[-1][1], dict):
                stack[-1][1][stack[-1][2]] = value
                stack[-1][2] = _NO_KEY
            else:
                stack[-1][1].append(value)
        return root


_NO_KEY = object()


def _hashable(value):
    if isinstance(value, list):
        return tuple(_hashable(item) for item in value)
    if isinstance(value, dict):
        return tuple((key, _hashable(item)) for key, item in value.items())
    return value


class ValueWriter(_c.ValueWriter, _Closing):
    """Writes one parameter value; the end() of the outermost container, or after a scalar, binds it and closes the
    writer."""

    def scalar(self, value):
        fast = value is None or isinstance(value, bool | float | str | bytes)
        fast = fast or (isinstance(value, int) and _INT64_MIN <= value <= _INT64_MAX)
        self._scalar(value if fast else (encode(value),))
        return self

    def begin_list(self):
        self._begin(LIST_BEGIN)
        return self

    def begin_map(self):
        self._begin(MAP_BEGIN)
        return self

    def key(self, key):
        self._begin(MAP_KEY)
        self.write(key.encode())
        return self.end()

    def key_stream(self, fileobj, chunk=1 << 16):
        """A map key of any length from a binary file of UTF-8 bytes."""
        self._begin(MAP_KEY)
        while data := fileobj.read(chunk):
            self.write(bytes(data))
        return self.end()

    def end(self):
        super().end()
        return self

    def value(self, value):
        """A scalar, a list or tuple, or a dict with str keys."""
        value = _plain(value)
        if isinstance(value, dict):
            if not all(isinstance(key, str) for key in value):
                raise TypeError("map keys must be str")
            self.begin_map()
            # The engine stores a map's entries in key byte order and expects them in that order.
            for key, item in sorted(value.items(), key=lambda entry: entry[0].encode()):
                self.key(key).value(item)
            return self.end()
        if isinstance(value, list | tuple) and not isinstance(value, RECORDS):
            self.begin_list()
            items, at = list(value), 0
            while (at := self._scalars(items, at)) < len(items):
                self.value(items[at])
                at += 1
            return self.end()
        return self.scalar(value)


_c._init(Error, (None, Database, Connection, Statement, None, Result, Batch, Lob, ValueReader, ValueWriter))
if hasattr(os, "register_at_fork"):
    os.register_at_fork(after_in_child=_c._mark_forked)
