"""The Python runner of tests/bindings/scenarios.txt (x_api_scenarios), the script the C and Java runners also run."""

import datetime
import decimal
import io
import struct
import threading
import time
import zlib
from pathlib import Path

import constellation as cn
import pytest

SCRIPT = Path(__file__).resolve().parents[1] / "scenarios.txt"
TYPES = {
    "NULL": 1,
    "BOOL": 2,
    "INT64": 3,
    "FLOAT64": 4,
    "DECIMAL": 5,
    "STRING": 6,
    "DATE": 8,
    "DATETIME": 12,
    "JSON": 25,
}
LONG = 64
DIAGS = ("", "SYNTAX", "UNKNOWN_NAME", "TYPE", "ARGUMENTS", "UNSUPPORTED", "NOT_ALLOWED", "OTHER")
EVENTS = ("", "STMT_END", "GRANT_WAIT", "SPILL", "COMMIT", "CHECKPOINT")


def cancel_running(conn, seconds):
    """Cancels the first statement to run on conn after seconds: a cancel reaches only the call that runs, and the
    prepare is one of its own."""
    time.sleep(seconds)
    while conn.progress()["state"] < 2:
        time.sleep(0)
    conn.cancel()


def scenarios():
    """(name, [(line number, expected error name or None, words)])."""
    found = []
    for number, line in enumerate(SCRIPT.read_text(encoding="utf-8").splitlines(), 1):
        if not line or line.startswith("#"):
            continue
        if line.startswith("scenario "):
            found.append((line[9:], []))
            continue
        error, step = None, line
        if line.startswith("!"):
            error, step = line[1:].split(" ", 1)
        found[-1][1].append((number, error, step))
    return found


def clock(nanos):
    seconds = nanos // 1_000_000_000
    return f"{seconds // 3600:02}:{seconds // 60 % 60:02}:{seconds % 60:02}.{nanos % 1_000_000_000:09}"


def offset(delta, zone=""):
    seconds = int(delta.total_seconds())
    sign, seconds = ("-", -seconds) if seconds < 0 else ("+", seconds)
    return f"{sign}{seconds // 3600:02}:{seconds // 60 % 60:02}" + (f"[{zone}]" if zone else "")


def nanos_of(value):
    return ((value.hour * 60 + value.minute) * 60 + value.second) * 1_000_000_000 + value.microsecond * 1000


def civil(days):
    """Days since 1970-01-01 as a proleptic Gregorian date (H. Hinnant's civil_from_days)."""
    z = days + 719468
    era = z // 146097
    doe = z - era * 146097
    yoe = (doe - doe // 1460 + doe // 36524 - doe // 146096) // 365
    doy = doe - (365 * yoe + yoe // 4 - yoe // 100)
    mp = (5 * doy + 2) // 153
    month = mp + 3 if mp < 10 else mp - 9
    return f"{yoe + era * 400 + (month <= 2):04}-{month:02}-{doy - (153 * mp + 2) // 5 + 1:02}"


def temporal(value):
    """A cn.Temporal, the form of a date or time that datetime cannot hold."""
    zoned = offset(datetime.timedelta(seconds=value.offset_seconds), value.zone)
    return {
        8: f"date:{civil(value.days)}",
        9: f"ltime:{clock(value.nanos)}",
        10: f"time:{clock(value.nanos)}{zoned}",
        11: f"ldt:{civil(value.days)}T{clock(value.nanos)}",
        12: f"dt:{civil(value.days)}T{clock(value.nanos)}{zoned}",
    }[value.type]


def text(value):
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, float):
        return f"f:{struct.unpack('<Q', struct.pack('<d', value))[0]:016x}"
    if isinstance(value, decimal.Decimal):
        return "d:" + format(value, "f")
    if isinstance(value, str | bytes):
        raw = value.encode() if isinstance(value, str) else value
        tag = "s" if isinstance(value, str) else "x"
        if len(raw) > LONG:
            return f"{tag}#{len(raw)}:{zlib.crc32(raw):08x}"
        return f'"{value}"' if isinstance(value, str) else "x:" + raw.hex()
    if isinstance(value, datetime.datetime):
        local = f"{value.date().isoformat()}T{clock(nanos_of(value))}"
        if value.tzinfo is None:
            return "ldt:" + local
        return "dt:" + local + offset(value.utcoffset(), getattr(value.tzinfo, "key", ""))
    if isinstance(value, datetime.date):
        return "date:" + value.isoformat()
    if isinstance(value, datetime.time):
        if value.tzinfo is None:
            return "ltime:" + clock(nanos_of(value))
        return "time:" + clock(nanos_of(value)) + offset(value.utcoffset())
    if isinstance(value, cn.Temporal):
        return temporal(value)
    if isinstance(value, cn.Duration):
        return f"dur:{value.months},{value.days},{value.seconds},{value.nanos}"
    if isinstance(value, list):
        return "[" + ",".join(text(item) for item in value) + "]"
    if isinstance(value, dict):
        return "{" + ",".join(f"{key}:{text(item)}" for key, item in value.items()) + "}"
    return f"?{type(value).__name__}"


class Run:
    def __init__(self, database):
        self.database = database
        self.names = {}
        self.timers = []
        self.error = None

    def step(self, line):
        verb, rest = line.split(" ", 1)
        words = rest.split(" ")
        names = self.names
        if verb == "connect":
            names[words[0]] = self.database.connect()
        elif verb in ("begin", "commit", "rollback"):
            getattr(names[words[0]], verb)()
        elif verb == "cancel":
            timer = threading.Thread(target=cancel_running, args=(names[words[0]], int(words[1]) / 1000))
            self.timers.append(timer)
            timer.start()
        elif verb == "prepare":
            name, conn, statement = rest.split(" ", 2)
            names[name] = names[conn].prepare(statement)
        elif verb == "bind":
            stmt, name, kind, value = rest.split(" ", 3)
            names[stmt].bind_text(name, TYPES[kind], value)
        elif verb == "execute":
            names[words[0]] = names[words[1]].execute()
        elif verb == "next":
            batch = names[words[1]].next_batch()
            assert batch is not None
            names[words[0]] = batch
            assert len(batch) > 0 if words[2] == "*" else len(batch) == int(words[2]), len(batch)
        elif verb == "eof":
            assert names[words[0]].next_batch() is None
        elif verb == "value":
            batch, col, row, want = rest.split(" ", 3)
            assert text(names[batch].value(int(col), int(row))) == want
        elif verb in ("labels", "properties"):
            batch, col, row, want = rest.split(" ", 3)
            element = names[batch].value(int(col), int(row))
            assert text(getattr(names[batch], verb)(element)) == want
        elif verb == "read":
            batch, col, row, start, want = rest.split(" ", 4)
            with names[batch].open(int(col), int(row)) as file:
                file.seek(int(start))
                assert f'"{file.read().decode()}"' == want
        elif verb in ("release", "close"):
            names[words[0]].close()
        elif verb == "template":
            name, statement = rest.split(" ", 1)
            self.database.add_template(name, statement)
        elif verb == "use":
            names[words[0]] = names[words[1]].template(words[2])
        elif verb in ("templates", "grammar"):
            names[words[0]] = getattr(names[words[1]], verb)()
        elif verb == "restrict":
            names[words[0]].restrict(getattr(cn, "CONN_" + words[1]))
        elif verb == "source":
            stmt, name, data = rest.split(" ", 2)
            names[stmt].bind_source(name, io.BytesIO(data.replace("\\n", "\n").encode()))
        elif verb == "diag":
            assert self.error == (words[0], words[1], words[2:])
        elif verb == "events":
            events, _ = self.database.read_events()
            assert EVENTS.index(words[0]) in [event[1] for event in events]
        elif verb == "handles":
            assert self.database.open_handles()[words[0]] == int(words[1])
        else:
            raise AssertionError(f"unknown verb {verb}")

    def close(self):
        for timer in self.timers:
            timer.join()
        for handle in reversed(self.names.values()):
            handle.close()


@pytest.mark.skipif(cn.version().startswith("constellation-stub"), reason="needs the engine")
@pytest.mark.parametrize("name, steps", scenarios(), ids=[name for name, _ in scenarios()])
def test_scenario(name, steps):  # noqa: ARG001 - the id names the scenario
    # CN_TEST(x_api_scenarios)
    with cn.open() as database:
        run = Run(database)
        try:
            for number, error, line in steps:
                if error is None:
                    run.step(line)
                    continue
                with pytest.raises(cn.Error) as raised:
                    run.step(line)
                assert raised.value.code == getattr(cn, error), f"line {number}: {raised.value}"
                got = raised.value
                run.error = (DIAGS[got.kind], got.name or "-", list(got.suggestions))
        finally:
            run.close()
