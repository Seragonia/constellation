"""The data and queries of bench_api.c in DuckDB and Kuzu, through their command-line shells.

    python -I compare.py ENGINE SHELL_EXE CSV_DIR DB N MODE

ENGINE is duckdb or kuzu, N the number of persons (as bench_api's N), MODE one of:
  load    creates DB from the CSV files written by bench_api --csv and prints the load times and the file size
  reads   checks every read query (its rows and the sum of their numbers), then times it the way bench_api does
  writes  runs the write statements on DB (it changes the database) and prints the counts before and after
  cold    runs one trivial query in a new shell process three times and prints the median wall time

Output lines are tab separated, with the kinds bench_api prints: RESULT, CHECK, UNSUPPORTED, FAILED, FILE, MEMORY,
COUNT, COLD. Times are seconds.
"""

import ctypes
import os
import re
import shutil
import statistics
import subprocess
import sys
import time
from ctypes import wintypes

STARTS, PATH_STARTS, PAIRS, PROP_LOOKUPS = 1000, 100, 20, 20
COMPANIES, WRITE_TXN, WRITE_AUTO, BULK_REPS = 1000, 1000, 200, 3
LONG_PASS = 60.0
WARM_BUDGET = 120.0
COUNT_ONLY = {"filter_return_100_rows"}


class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
    _fields_ = [
        ("cb", wintypes.DWORD),
        ("PageFaultCount", wintypes.DWORD),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
    ]


PSAPI = ctypes.WinDLL("psapi")
PSAPI.GetProcessMemoryInfo.argtypes = [ctypes.c_void_p, ctypes.POINTER(PROCESS_MEMORY_COUNTERS), wintypes.DWORD]
LAST_RETURNCODE = 0
ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
TIME_LINE = re.compile(r"Time: ([0-9.]+)(ms|s) \(compiling\), ([0-9.]+)(ms|s) \(executing\)")
DUCK_MARK = re.compile(r"^T(\d+)\s*$", re.M)
TUPLES_LINE = re.compile(r"\(\d+ tuples?\)")
COLUMNS_LINE = re.compile(r"\(\d+ columns?\)")


def peak_bytes(handle):
    counters = PROCESS_MEMORY_COUNTERS()
    counters.cb = ctypes.sizeof(counters)
    if not PSAPI.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
        return 0
    return counters.PeakWorkingSetSize


SESSION_LIMIT = 300.0
TIMED_OUT = False


def run_shell(args, script, want_peak=False):
    global TIMED_OUT
    start = time.perf_counter()
    proc = subprocess.Popen(
        args,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    TIMED_OUT = False
    try:
        out, _ = proc.communicate(script, timeout=SESSION_LIMIT)
    except subprocess.TimeoutExpired:
        proc.kill()
        out, _ = proc.communicate()
        TIMED_OUT = True
    global LAST_RETURNCODE
    LAST_RETURNCODE = proc.returncode
    wall = time.perf_counter() - start
    peak = peak_bytes(proc._handle) if want_peak else 0
    return out, wall, peak


class Engine:
    def __init__(self, name, shell, db):
        self.name = name
        self.db = db
        shell = os.path.abspath(shell)
        if name == "duckdb":
            self.args = [shell, "-no-agent", db]
            self.head = ".mode csv\n.headers off\n"
            self.load_head = ".timer on\n.mode csv\n.headers off\n"
        elif name == "constellation":
            self.args = [shell, db]
            self.head = ""
            self.load_head = ""
        else:
            self.args = [shell, db]
            self.head = ":mode csv\n"
            self.load_head = ":mode csv\n"

    def timing_mark(self):
        if self.name == "duckdb":
            return "SELECT 'T' || epoch_us(get_current_timestamp());"
        return None

    def statement_times(self, out):
        """The seconds of every statement that printed a timing line (Kuzu)."""
        return [
            (float(a) * (0.001 if ua == "ms" else 1.0) + float(b) * (0.001 if ub == "ms" else 1.0))
            for a, ua, b, ub in TIME_LINE.findall(out)
        ]

    def mark_times(self, out):
        return [int(x) / 1e6 for x in DUCK_MARK.findall(out)]

    def rows_and_errors(self, out):
        """The data rows and the error lines of one session. Kuzu prints a header, the rows and a tuple count per
        result, with progress lines in between; DuckDB prints rows only (headers off)."""
        lines = [ANSI.sub("", x).rstrip("\r") for x in out.splitlines()]
        if self.name == "duckdb":
            errors = [x for x in lines if re.search(r"Error|Exception", x)]
            rows = [x for x in lines if x.strip() and not re.search(r"Error|Exception", x) and not x.startswith("T")]
            return rows, errors
        rows, errors, block = [], [], []
        for line in lines:
            if (
                not line.strip()
                or "Pipelines" in line
                or "Progress" in line
                or line.startswith("[")
                or line.startswith("Time:")
                or line.startswith("Opening")
                or line.startswith("Enter ")
                or line.startswith("mode set")
            ):
                continue
            if TUPLES_LINE.fullmatch(line):
                rows.extend(block[1:])
                block = []
            elif COLUMNS_LINE.fullmatch(line):
                continue
            elif "Error" in line or "exception" in line.lower():
                errors.append(line)
                block = []
            else:
                block.append(line)
        return rows, errors


def sum_numbers(rows):
    total = 0.0
    for row in rows:
        for field in row.split(","):
            try:
                total += float(field)
            except ValueError:
                pass
    return total


def read_starts(csv_dir):
    with open(os.path.join(csv_dir, "starts.csv")) as f:
        return [tuple(int(x) for x in line.split(",")) for line in f if line.strip()]


def pair_from(k, n):
    return k % n


def pair_to(k, n):
    return (k * 37 + 11) % n


# name, executions, kind, DuckDB text, Kuzu text, DuckDB check text or None, Kuzu check text or None.
# Placeholders: {p} the first start (a property id: the engine id minus one), {q} the second, {s} the name 'p{p}'.
READS = [
    (
        "point_by_engine_id",
        STARTS,
        "engine",
        "SELECT age FROM person WHERE rowid = {p};",
        "MATCH (n:Person) WHERE offset(id(n)) = {p} RETURN n.age;",
        None,
        None,
    ),
    (
        "point_by_id_property",
        PROP_LOOKUPS,
        "prop",
        "SELECT age FROM person WHERE id = {p};",
        "MATCH (n:Person) WHERE n.id = {p} RETURN n.age;",
        None,
        None,
    ),
    (
        "point_by_name_unindexed",
        PROP_LOOKUPS,
        "name",
        "SELECT age FROM person WHERE name = '{s}';",
        "MATCH (n:Person) WHERE n.name = '{s}' RETURN n.age;",
        None,
        None,
    ),
    (
        "filter_points_1pct",
        1,
        "none",
        "SELECT count(*) FROM person WHERE points < 100;",
        "MATCH (n:Person) WHERE n.points < 100 RETURN count(*);",
        None,
        None,
    ),
    (
        "filter_points_50pct",
        1,
        "none",
        "SELECT count(*) FROM person WHERE points < 5000;",
        "MATCH (n:Person) WHERE n.points < 5000 RETURN count(*);",
        None,
        None,
    ),
    (
        "filter_city_equal",
        1,
        "none",
        "SELECT count(*) FROM person WHERE city = 'city07';",
        "MATCH (n:Person) WHERE n.city = 'city07' RETURN count(*);",
        None,
        None,
    ),
    (
        "filter_bio_prefix",
        1,
        "none",
        "SELECT count(*) FROM person WHERE starts_with(bio, 'eng');",
        "MATCH (n:Person) WHERE n.bio STARTS WITH 'eng' RETURN count(*);",
        None,
        None,
    ),
    (
        "filter_active_flag",
        1,
        "none",
        "SELECT count(*) FROM person WHERE active = true;",
        "MATCH (n:Person) WHERE n.active = true RETURN count(*);",
        None,
        None,
    ),
    (
        "filter_join_date_range",
        1,
        "none",
        "SELECT count(*) FROM person WHERE joined >= DATE '2020-01-01' AND joined < DATE '2022-01-01';",
        "MATCH (n:Person) WHERE n.joined >= date('2020-01-01') AND n.joined < date('2022-01-01') RETURN count(*);",
        None,
        None,
    ),
    (
        "filter_conjunction_of_three",
        1,
        "none",
        "SELECT count(*) FROM person WHERE points < 5000 AND city = 'city07' AND active = true;",
        "MATCH (n:Person) WHERE n.points < 5000 AND n.city = 'city07' AND n.active = true RETURN count(*);",
        None,
        None,
    ),
    (
        "filter_return_100_rows",
        1,
        "none",
        "SELECT name, age, city FROM person WHERE points < 5000 LIMIT 100;",
        "MATCH (n:Person) WHERE n.points < 5000 RETURN n.name, n.age, n.city LIMIT 100;",
        None,
        None,
    ),
    ("agg_count_all", 1, "none", "SELECT count(*) FROM person;", "MATCH (n:Person) RETURN count(*);", None, None),
    (
        "agg_int_sum_avg_min_max",
        1,
        "none",
        "SELECT sum(points), avg(points), min(points), max(points) FROM person;",
        "MATCH (n:Person) RETURN sum(n.points), avg(n.points), min(n.points), max(n.points);",
        None,
        None,
    ),
    (
        "agg_float_sum_avg_min_max",
        1,
        "none",
        "SELECT sum(score), avg(score), min(score), max(score) FROM person;",
        "MATCH (n:Person) RETURN sum(n.score), avg(n.score), min(n.score), max(n.score);",
        None,
        None,
    ),
    (
        "agg_count_distinct_city",
        1,
        "none",
        "SELECT count(DISTINCT city) FROM person;",
        "MATCH (n:Person) RETURN count(DISTINCT n.city);",
        None,
        None,
    ),
    (
        "agg_group_city",
        1,
        "none",
        "SELECT city, count(*) AS c, avg(age) AS a FROM person GROUP BY city;",
        "MATCH (n:Person) RETURN n.city AS city, count(*) AS c, avg(n.age) AS a;",
        None,
        None,
    ),
    (
        "agg_group_age_city",
        1,
        "none",
        "SELECT age, city, count(*) AS c FROM person GROUP BY age, city;",
        "MATCH (n:Person) RETURN n.age AS age, n.city AS city, count(*) AS c;",
        None,
        None,
    ),
    (
        "agg_group_having",
        1,
        "none",
        "SELECT city, count(*) AS c, avg(age) AS a FROM person GROUP BY city HAVING avg(age) > 47.5;",
        "MATCH (n:Person) WITH n.city AS city, count(*) AS c, avg(n.age) AS a WHERE a > 47.5 RETURN city, c, a;",
        None,
        None,
    ),
    (
        "agg_global_filtered",
        1,
        "none",
        "SELECT count(*), sum(score), avg(age) FROM person WHERE points < 5000;",
        "MATCH (n:Person) WHERE n.points < 5000 RETURN count(*), sum(n.score), avg(n.age);",
        None,
        None,
    ),
    (
        "sort_top10_int",
        1,
        "none",
        "SELECT id, age FROM person ORDER BY age DESC, id LIMIT 10;",
        "MATCH (n:Person) RETURN n.id AS id, n.age AS age ORDER BY age DESC, id LIMIT 10;",
        None,
        None,
    ),
    (
        "sort_top10_string",
        1,
        "none",
        "SELECT id, name FROM person ORDER BY name LIMIT 10;",
        "MATCH (n:Person) RETURN n.id AS id, n.name AS name ORDER BY name LIMIT 10;",
        None,
        None,
    ),
    (
        "sort_top100_two_keys",
        1,
        "none",
        "SELECT id, points FROM person ORDER BY points DESC, id LIMIT 100;",
        "MATCH (n:Person) RETURN n.id AS id, n.points AS points ORDER BY points DESC, id LIMIT 100;",
        None,
        None,
    ),
    (
        "sort_all_rows",
        1,
        "none",
        "SELECT count(*) FROM (SELECT id, points FROM person ORDER BY points, id);",
        "MATCH (n:Person) WITH n.id AS id, n.points AS points ORDER BY points, id LIMIT 1000000000 RETURN count(*);",
        "SELECT id, points FROM person ORDER BY points, id;",
        "MATCH (n:Person) RETURN n.id AS id, n.points AS points ORDER BY points, id;",
    ),
    (
        "distinct_low_card_city",
        1,
        "none",
        "SELECT DISTINCT city FROM person;",
        "MATCH (n:Person) RETURN DISTINCT n.city;",
        None,
        None,
    ),
    (
        "distinct_high_card_name",
        1,
        "none",
        "SELECT count(*) FROM (SELECT DISTINCT name FROM person);",
        "MATCH (n:Person) WITH DISTINCT n.name AS name RETURN count(*);",
        "SELECT DISTINCT name FROM person;",
        "MATCH (n:Person) RETURN DISTINCT n.name;",
    ),
    (
        "join_works_at_company_filter",
        1,
        "none",
        "SELECT count(*) FROM works_at w JOIN company c ON c.id = w.dst WHERE c.name = 'co17';",
        "MATCH (p:Person)-[:WORKS_AT]->(c:Company) WHERE c.name = 'co17' RETURN count(*);",
        None,
        None,
    ),
    (
        "join_same_city_neighbour",
        1,
        "none",
        "SELECT count(DISTINCT a.id) FROM knows k JOIN person a ON a.id = k.src JOIN person b ON b.id = k.dst "
        "WHERE a.city = b.city;",
        "MATCH (a:Person)-[:KNOWS]->(b:Person) WHERE a.city = b.city RETURN count(DISTINCT a);",
        None,
        None,
    ),
    (
        "join_friends_of_friends_all",
        1,
        "none",
        "SELECT count(*) FROM knows k1 JOIN knows k2 ON k2.src = k1.dst;",
        "MATCH (a:Person)-[:KNOWS]->()-[:KNOWS]->(b:Person) RETURN count(*);",
        None,
        None,
    ),
    (
        "join_triangles",
        1,
        "none",
        "SELECT count(*) FROM knows k1 JOIN knows k2 ON k2.src = k1.dst JOIN knows k3 ON k3.src = k2.dst "
        "AND k3.dst = k1.src;",
        "MATCH (a:Person)-[:KNOWS]->(b:Person)-[:KNOWS]->(c:Person)-[:KNOWS]->(a) RETURN count(*);",
        None,
        None,
    ),
    (
        "optional_knows_active",
        1,
        "none",
        "SELECT count(*), count(x.qid) FROM person p LEFT JOIN (SELECT k.src AS src, q.id AS qid FROM knows k "
        "JOIN person q ON q.id = k.dst WHERE q.active = true) x ON x.src = p.id WHERE p.points < 1000;",
        "MATCH (p:Person) WHERE p.points < 1000 OPTIONAL MATCH (p)-[:KNOWS]->(q:Person) WHERE q.active = true "
        "RETURN count(*), count(q);",
        None,
        None,
    ),
    (
        "join_same_age_pairs",
        1,
        "none",
        "SELECT count(*) FROM person a JOIN person b ON a.age = b.age AND a.id < b.id;",
        "MATCH (a:Person), (b:Person) WHERE a.age = b.age AND a.id < b.id RETURN count(*);",
        None,
        None,
    ),
    (
        "hop1_count",
        STARTS,
        "engine",
        "SELECT count(*) FROM knows WHERE src = {p};",
        "MATCH (a:Person)-[:KNOWS]->(b) WHERE a.id = {p} RETURN count(b);",
        None,
        None,
    ),
    (
        "hop2_count_distinct",
        STARTS,
        "engine",
        "SELECT count(DISTINCT k2.dst) FROM knows k1 JOIN knows k2 ON k2.src = k1.dst WHERE k1.src = {p};",
        "MATCH (a:Person)-[:KNOWS]->()-[:KNOWS]->(b) WHERE a.id = {p} RETURN count(DISTINCT b);",
        None,
        None,
    ),
    (
        "var_length_1_3",
        PATH_STARTS,
        "engine",
        "WITH RECURSIVE r(node, depth) AS (SELECT dst, 1 FROM knows WHERE src = {p} UNION "
        "SELECT k.dst, r.depth + 1 FROM r JOIN knows k ON k.src = r.node WHERE r.depth < 3) "
        "SELECT count(DISTINCT node) FROM r;",
        "MATCH (a:Person)-[:KNOWS*1..3]->(b) WHERE a.id = {p} RETURN count(DISTINCT b);",
        None,
        None,
    ),
    (
        "var_length_1_3_filter_nodes",
        PATH_STARTS,
        "engine",
        "WITH RECURSIVE r(node, depth) AS (SELECT k.dst, 1 FROM knows k JOIN person p ON p.id = k.dst "
        "WHERE k.src = {p} AND p.points < 5000 AND (SELECT points FROM person WHERE id = {p}) < 5000 UNION "
        "SELECT k.dst, r.depth + 1 FROM r JOIN knows k ON k.src = r.node JOIN person p ON p.id = k.dst "
        "WHERE r.depth < 3 AND p.points < 5000) SELECT count(DISTINCT node) FROM r;",
        "MATCH p = (a:Person)-[:KNOWS*1..3]->(b) WHERE a.id = {p} AND all(x IN nodes(p) WHERE x.points < 5000) "
        "RETURN count(DISTINCT b);",
        None,
        None,
    ),
    (
        "shortest_path",
        PATH_STARTS,
        "pair",
        "WITH RECURSIVE r(node, depth) AS (SELECT {p}::BIGINT, 0 UNION SELECT k.dst, r.depth + 1 FROM r "
        "JOIN knows k ON k.src = r.node WHERE r.depth < 20) SELECT min(depth) FROM r WHERE node = {q} "
        "AND depth > 0 HAVING min(depth) IS NOT NULL;",
        "MATCH p = (a:Person)-[:KNOWS* SHORTEST 1..30]->(b:Person) WHERE a.id = {p} AND b.id = {q} RETURN length(p);",
        None,
        None,
    ),
    (
        "all_shortest_paths",
        PAIRS,
        "pair",
        "WITH RECURSIVE dist(node, depth) AS (SELECT {p}::BIGINT, 0 UNION SELECT k.dst, dist.depth + 1 FROM dist "
        "JOIN knows k ON k.src = dist.node WHERE dist.depth < 20), len AS (SELECT min(depth) AS l FROM dist "
        "WHERE node = {q} AND depth > 0), walks(node, depth) AS (SELECT {p}::BIGINT, 0 UNION ALL SELECT k.dst, "
        "w.depth + 1 FROM walks w JOIN knows k ON k.src = w.node JOIN len ON w.depth < len.l) "
        "SELECT count(*) FROM walks w JOIN len ON w.depth = len.l WHERE w.node = {q};",
        "MATCH p = (a:Person)-[:KNOWS* ALL SHORTEST 1..30]->(b:Person) "
        "WHERE a.id = {p} AND b.id = {q} RETURN count(p);",
        None,
        None,
    ),
]


def statements(template, kind, starts, executions):
    if kind == "none":
        return [template]
    out = []
    for k in range(executions):
        p, q = starts[k][0], starts[k][1]
        out.append(template.replace("{p}", str(p)).replace("{q}", str(q)).replace("{s}", "p%d" % p))
    return out


def terminate(stmts):
    return [s if s.endswith(";") else s + ";" for s in stmts]


def passes_script(eng, body, mark, passes):
    """DuckDB: a mark, the statements and a mark per pass; Kuzu times each statement itself."""
    if eng.name == "duckdb":
        return "".join("%s\n%s%s\n" % (mark, body, mark) for _ in range(passes))
    return body * passes


def pass_durations(eng, out, k, passes):
    if eng.name == "duckdb":
        marks = eng.mark_times(out)
        if len(marks) < 2 * passes:
            return None
        return tuple(marks[2 * i + 1] - marks[2 * i] for i in range(passes))
    times = eng.statement_times(out)
    if len(times) < passes * k:
        return None
    return tuple(sum(times[i * k : (i + 1) * k]) for i in range(passes))


def warm_pass(eng, stmts, budget):
    """The first pass, as bench_api runs it: statements in order, stopping once the budget is spent. The rows are
    kept for the answer check. Returns (executions, seconds, rows, error)."""
    mark = eng.timing_mark()
    done, seconds, rows, batch = 0, 0.0, [], 20
    while done < len(stmts) and (done == 0 or seconds < budget):
        chunk = stmts[done : done + batch]
        out, _, _ = run_shell(eng.args, eng.head + passes_script(eng, "\n".join(chunk) + "\n", mark, 1))
        got = pass_durations(eng, out, len(chunk), 1)
        found, errors = eng.rows_and_errors(out)
        if TIMED_OUT:
            return done, seconds, rows, "did not finish in 5 min"
        if errors:
            return done, seconds, rows, errors[0].strip()
        if got is None:
            if LAST_RETURNCODE != 0:
                return done, seconds, rows, "process exited with code %d (a crash)" % LAST_RETURNCODE
            return done, seconds, rows, "timing output not parsed"
        rows.extend(found)
        seconds += got[0]
        done += len(chunk)
        batch = 1 if got[0] > 1.0 else 20
    return done, seconds, rows, None


def timed_pass(eng, stmts):
    """The second pass, timed. Below one second two more passes run and the median of the three is reported."""
    mark = eng.timing_mark()
    body = "\n".join(stmts) + "\n"
    out, _, _ = run_shell(eng.args, eng.head + passes_script(eng, body, mark, 1))
    first = pass_durations(eng, out, len(stmts), 1)
    if first is None:
        return None
    if first[0] >= 1.0:
        return [first[0]]
    out, _, _ = run_shell(eng.args, eng.head + passes_script(eng, body, mark, 2))
    more = pass_durations(eng, out, len(stmts), 2)
    if more is None:
        return None
    return [first[0]] + list(more)


def do_load(eng, csv_dir):
    if os.path.isdir(eng.db):
        shutil.rmtree(eng.db)
    elif os.path.exists(eng.db):
        os.remove(eng.db)
    script = load_statements(eng.name, csv_dir)
    out, wall, peak = run_shell(eng.args, eng.load_head + "\n".join(script) + "\n", want_peak=True)
    if eng.name == "duckdb":
        times = [float(x) for x in re.findall(r"Run Time \(s\): real ([0-9.]+)", out)]
    else:
        times = eng.statement_times(out)
    if len(times) != len(script):
        print("FAILED\tload\t%d timings for %d statements" % (len(times), len(script)))
        print(out[-2000:])
        return
    print("RESULT\tload_statements\t%d\t%.6f\t1\t0\t0\tprocess wall %.3f" % (len(script), sum(times), wall))
    print("FILE\tbytes_after_load\t%d" % file_bytes(eng.db))
    print("MEMORY\tload\tprocess_peak\t%d" % peak)
    sys.stdout.flush()


def load_statements(engine, csv_dir):
    if engine == "duckdb":
        return [
            "CREATE TABLE person(id BIGINT PRIMARY KEY, name VARCHAR, age BIGINT, points BIGINT, city VARCHAR, "
            "score DOUBLE, active BOOLEAN, joined DATE, bio VARCHAR);",
            "COPY person FROM '%s/persons.csv' (HEADER false);" % csv_dir,
            "CREATE TABLE company(id BIGINT PRIMARY KEY, name VARCHAR);",
            "COPY company FROM '%s/companies.csv' (HEADER false);" % csv_dir,
            "CREATE TABLE knows(src BIGINT, dst BIGINT);",
            "COPY knows FROM '%s/knows.csv' (HEADER false);" % csv_dir,
            "CREATE TABLE works_at(src BIGINT, dst BIGINT, since BIGINT);",
            "COPY works_at FROM '%s/works_at.csv' (HEADER false);" % csv_dir,
            "CREATE INDEX knows_src ON knows(src);",
            "CHECKPOINT;",
        ]
    return [
        "CREATE NODE TABLE Person(id INT64, name STRING, age INT64, points INT64, city STRING, score DOUBLE, "
        "active BOOL, joined DATE, bio STRING, PRIMARY KEY(id));",
        "CREATE NODE TABLE Company(id INT64, name STRING, PRIMARY KEY(id));",
        "CREATE REL TABLE KNOWS(FROM Person TO Person);",
        "CREATE REL TABLE WORKS_AT(FROM Person TO Company, since INT64);",
        "COPY Person FROM '%s/persons.csv';" % csv_dir,
        "COPY Company FROM '%s/companies.csv';" % csv_dir,
        "COPY KNOWS FROM '%s/knows.csv';" % csv_dir,
        "COPY WORKS_AT FROM '%s/works_at.csv';" % csv_dir,
        "CHECKPOINT;",
    ]


def file_bytes(db):
    if os.path.isdir(db):
        return sum(os.path.getsize(os.path.join(root, f)) for root, _, files in os.walk(db) for f in files)
    return os.path.getsize(db) if os.path.exists(db) else 0


NO_EQUIVALENT = {
    ("kuzu", "point_by_engine_id"): "Kuzu's offset of a node does not follow the load order: offset k is not person k "
    "(the sums differ), so there is no engine-id lookup",
}


def do_reads(eng, csv_dir):
    starts = read_starts(csv_dir)
    for name, executions, kind, duck, kuzu, duck_check, kuzu_check in READS:
        if (eng.name, name) in NO_EQUIVALENT:
            print("UNSUPPORTED\t%s\t%s" % (name, NO_EQUIVALENT[(eng.name, name)]))
            sys.stdout.flush()
            continue
        template = duck if eng.name == "duckdb" else kuzu
        check_template = (duck_check or duck) if eng.name == "duckdb" else (kuzu_check or kuzu)
        stmts = terminate(statements(template, kind, starts, executions))
        done, warm, rows, error = warm_pass(eng, stmts, WARM_BUDGET)
        if error is None and check_template != template:
            check_script = eng.head + "\n".join(terminate([check_template])) + "\n"
            check_out, _, _ = run_shell(eng.args, check_script)
            rows, errors = eng.rows_and_errors(check_out)
            if errors:
                error = errors[0].strip()
        if error == "did not finish in 5 min":
            print("DID_NOT_FINISH	%s	%d	%.3f	limit 300 s" % (name, done, warm))
            sys.stdout.flush()
            continue
        if error is not None:
            word = (
                "UNSUPPORTED"
                if re.search(r"Parser|Binder|syntax|[Nn]ot (supported|implemented)|[Uu]nsupported", error)
                else "FAILED"
            )
            print("%s\t%s\t%s" % (word, name, error))
            sys.stdout.flush()
            continue
        if name in COUNT_ONLY:
            print("CHECK\t%s\t%d\tcount_only" % (name, len(rows)))
        else:
            print("CHECK\t%s\t%d\t%.9g" % (name, len(rows), sum_numbers(rows)))
        if warm > LONG_PASS:
            print("RESULT\t%s\t%d\t%.6f\t1\t%d\t%.9g" % (name, done, warm, len(rows), sum_numbers(rows)))
            sys.stdout.flush()
            continue
        passes = timed_pass(eng, stmts[:done])
        if passes is None:
            print("FAILED\t%s\ttiming output not parsed" % name)
            sys.stdout.flush()
            continue
        print(
            "RESULT\t%s\t%d\t%.6f\t%d\t%d\t%.9g"
            % (name, done, statistics.median(passes), len(passes), len(rows), sum_numbers(rows))
        )
        sys.stdout.flush()


def write_statements(engine, n, name, k):
    """The statements of one write for index k."""
    if name.startswith("write_create_node"):
        node_id = 900000000 + k
        if engine == "duckdb":
            return ["INSERT INTO person (id, name, age) VALUES (%d, 'w%d', 1);" % (node_id, k)]
        return ["CREATE (n:Person {id: %d, name: 'w%d', age: 1});" % (node_id, k)]
    if name.startswith("write_create_rel"):
        a, b = pair_from(k, n), pair_to(k, n)
        if engine == "duckdb":
            return [
                "INSERT INTO knows SELECT p.id, q.id FROM person p, person q WHERE p.rowid = %d AND q.rowid = %d;"
                % (a, b)
            ]
        return ["MATCH (a:Person), (b:Person) WHERE a.id = %d AND b.id = %d " "CREATE (a)-[:KNOWS]->(b);" % (a, b)]
    if name.startswith("write_update_node"):
        score = repr(0.5 + float(k))
        if engine == "duckdb":
            return ["UPDATE person SET score = %s WHERE rowid = %d;" % (score, k)]
        return ["MATCH (n:Person) WHERE n.id = %d SET n.score = %s;" % (k, score)]
    if name.startswith("write_delete_rel"):
        a, b = pair_from(k, n), pair_to(k, n)
        if engine == "duckdb":
            return ["DELETE FROM knows WHERE src = %d AND dst = %d;" % (a, b)]
        return ["MATCH (a:Person)-[r:KNOWS]->(b:Person) WHERE a.id = %d AND b.id = %d DELETE r;" % (a, b)]
    if name.startswith("write_delete_node"):
        if engine == "duckdb":
            return [
                "DELETE FROM knows WHERE src = %d OR dst = %d;" % (k, k),
                "DELETE FROM works_at WHERE src = %d;" % k,
                "DELETE FROM person WHERE rowid = %d;" % k,
            ]
        return ["MATCH (n:Person) WHERE n.id = %d DETACH DELETE n;" % k]
    if name.startswith("write_bulk_update"):
        if engine == "duckdb":
            return ["UPDATE person SET score = score + 1;"]
        return ["MATCH (n:Person) SET n.score = n.score + 1;"]
    if name.startswith("write_bulk_delete_10pct_txn"):
        if engine == "duckdb":
            return [
                "DELETE FROM knows WHERE src IN (SELECT id FROM person WHERE points < 1000) OR dst IN "
                "(SELECT id FROM person WHERE points < 1000);",
                "DELETE FROM works_at WHERE src IN (SELECT id FROM person WHERE points < 1000);",
                "DELETE FROM person WHERE points < 1000;",
            ]
        return ["MATCH (n:Person) WHERE n.points < 1000 DETACH DELETE n;"]
    if name.startswith("write_bulk_delete_10pct_auto"):
        band = "points >= 1000 AND points < 2000"
        if engine == "duckdb":
            return [
                "DELETE FROM knows WHERE src IN (SELECT id FROM person WHERE %s) OR dst IN "
                "(SELECT id FROM person WHERE %s);" % (band, band),
                "DELETE FROM works_at WHERE src IN (SELECT id FROM person WHERE %s);" % band,
                "DELETE FROM person WHERE %s;" % band,
            ]
        return ["MATCH (n:Person) WHERE n.points >= 1000 AND n.points < 2000 DETACH DELETE n;"]
    raise ValueError(name)


WRITES = [
    ("write_create_node_txn", True, 0, WRITE_TXN),
    ("write_create_node_auto", False, WRITE_TXN, WRITE_AUTO),
    ("write_create_rel_txn", True, 0, WRITE_TXN),
    ("write_create_rel_auto", False, WRITE_TXN, WRITE_AUTO),
    ("write_update_node_txn", True, 0, WRITE_TXN),
    ("write_update_node_auto", False, WRITE_TXN, WRITE_AUTO),
    ("write_delete_rel_txn", True, 0, WRITE_TXN),
    ("write_delete_rel_auto", False, WRITE_TXN, WRITE_AUTO),
    ("write_delete_node_txn", True, 0, WRITE_TXN),
    ("write_delete_node_auto", False, WRITE_TXN, WRITE_AUTO),
    ("write_bulk_update_txn", True, 0, BULK_REPS),
    ("write_bulk_update_auto", False, 0, BULK_REPS),
    ("write_bulk_delete_10pct_txn", True, 0, 1),
    ("write_bulk_delete_10pct_auto", False, 0, 1),
]


def count_queries(engine):
    if engine == "duckdb":
        return [
            ("persons", "SELECT count(*) FROM person;"),
            ("knows", "SELECT count(*) FROM knows;"),
            ("works_at", "SELECT count(*) FROM works_at;"),
        ]
    return [
        ("persons", "MATCH (n:Person) RETURN count(*);"),
        ("knows", "MATCH ()-[r:KNOWS]->() RETURN count(*);"),
        ("works_at", "MATCH ()-[r:WORKS_AT]->() RETURN count(*);"),
    ]


def print_counts(eng, when):
    for name, query in count_queries(eng.name):
        out, _, _ = run_shell(eng.args, eng.head + query + "\n")
        rows, errors = eng.rows_and_errors(out)
        if errors or not rows:
            print("FAILED\t%s\t%s" % (name, errors[0].strip() if errors else "no row"))
        else:
            print("COUNT\t%s\t%s\t%s" % (when, name, rows[-1].strip()))
    sys.stdout.flush()


def do_writes(eng, n):
    print_counts(eng, "before_writes")
    for name, txn, first, count in WRITES:
        body = []
        for k in range(first, first + count):
            body.extend(terminate(write_statements(eng.name, n, name, k)))
        mark = eng.timing_mark()
        if eng.name == "duckdb":
            if txn:
                # Inside a transaction every timestamp is the start of the transaction, so the statements are timed as
                # the wall time of the session with them minus the wall time of the same session without them.
                _, base_wall, _ = run_shell(eng.args, eng.head + "BEGIN;\nCOMMIT;\n")
                out, full_wall, _ = run_shell(eng.args, eng.head + "BEGIN;\n" + "\n".join(body) + "\nCOMMIT;\n")
                seconds = full_wall - base_wall
            else:
                out, _, _ = run_shell(eng.args, eng.head + mark + "\n" + "\n".join(body) + "\n" + mark + "\n")
                marks = eng.mark_times(out)
                seconds = marks[-1] - marks[-2] if len(marks) >= 2 else None
            errors = [x for x in out.splitlines() if re.search(r"Error|Exception", x)]
        else:
            if txn:
                script = "BEGIN TRANSACTION;\n" + "\n".join(body) + "\nCOMMIT;\n"
            else:
                script = "\n".join(body) + "\n"
            out, _, _ = run_shell(eng.args, eng.head + script)
            times = eng.statement_times(out)
            # Kuzu prints a timing line for BEGIN and for COMMIT as well.
            seconds = sum(times[1:-1]) if txn and len(times) == len(body) + 2 else (sum(times) if not txn else None)
            errors = [x for x in out.splitlines() if "Error" in x or "exception" in x.lower()]
        if seconds is None or errors:
            print("FAILED\t%s\t%s" % (name, errors[0].strip() if errors else "no timing"))
        else:
            print("RESULT\t%s\t%d\t%.6f\t1\t0\t0" % (name, count, seconds))
        sys.stdout.flush()
    print_counts(eng, "after_writes")


def do_cold(eng):
    query = (
        "SELECT age FROM person WHERE rowid = 0;"
        if eng.name == "duckdb"
        else "MATCH (n:Person) WHERE offset(id(n)) = 0 RETURN n.age;"
    )
    walls = []
    for _ in range(3):
        if eng.name == "constellation":
            _, wall, _ = run_shell(eng.args + ["MATCH (n) WHERE id(n) = 1 RETURN n.age"], "")
        else:
            _, wall, _ = run_shell(eng.args, eng.head + query + "\n")
        walls.append(wall)
    print(
        "COLD	%s	median_wall	%.6f	min	%.6f	max	%.6f"
        % (eng.name, statistics.median(walls), min(walls), max(walls))
    )


def main():
    engine, shell, csv_dir, db, n_text, mode = sys.argv[1:7]
    n = int(n_text)
    csv_dir = os.path.abspath(csv_dir).replace("\\", "/")
    eng = Engine(engine, shell, os.path.abspath(db))
    if mode == "load":
        do_load(eng, csv_dir)
    elif mode == "reads":
        do_reads(eng, csv_dir)
    elif mode == "writes":
        do_writes(eng, n)
    elif mode == "cold":
        do_cold(eng)
    else:
        sys.exit("unknown mode " + mode)


if __name__ == "__main__":
    main()
