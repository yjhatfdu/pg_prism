#!/usr/bin/env python3
"""Check concurrent ClickBench reads against one shared DuckDB instance."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, ExitStack
import ctypes as C
import math
from pathlib import Path
import signal
import statistics
import threading
import time

import clickbench_parquet
from clickbench import canonical_query, prepare_clickbench, rows_fingerprint
from single_table import MODES, Session, execution_plan, main, mirror_plan, sql_literal, terminate


class DuckResult(C.Structure):
    # duckdb_result from the pinned DuckDB 2.0 C API.
    _fields_ = [("column_count", C.c_uint64), ("row_count", C.c_uint64), ("rows_changed", C.c_uint64),
                ("columns", C.c_void_p), ("error", C.c_void_p), ("internal", C.c_void_p)]


class DuckDB:
    def __init__(self, path):
        self.lib = C.CDLL(str(path))
        ptr = C.c_void_p
        handle = C.POINTER(ptr)
        result = C.POINTER(DuckResult)
        text = C.c_char_p
        index = C.c_uint64
        signatures = {
            "library_version": (text, []),
            "open": (C.c_int, [text, handle]),
            "close": (None, [handle]),
            "connect": (C.c_int, [ptr, handle]),
            "disconnect": (None, [handle]),
            "query": (C.c_int, [ptr, text, result]),
            "result_error": (text, [result]),
            "row_count": (index, [result]),
            "column_count": (index, [result]),
            "value_varchar": (ptr, [result, index, index]),
            "free": (None, [ptr]),
            "destroy_result": (None, [result]),
        }
        for name, (signature, arguments) in signatures.items():
            function = getattr(self.lib, "duckdb_" + name)
            function.restype, function.argtypes = signature, arguments
        self.version = self.lib.duckdb_library_version().decode()
        if not self.version.startswith("v2.0."):
            raise RuntimeError(f"expected DuckDB 2.0 for this C API harness, found {self.version}")
        self.db = ptr()

    def __enter__(self):
        if self.lib.duckdb_open(None, C.byref(self.db)):
            raise RuntimeError("could not open DuckDB")
        return self

    def __exit__(self, *_):
        self.lib.duckdb_close(C.byref(self.db))

    @contextmanager
    def connect(self):
        conn = C.c_void_p()
        if self.lib.duckdb_connect(self.db, C.byref(conn)):
            raise RuntimeError("could not connect to shared DuckDB")
        try:
            yield lambda sql: self.run(conn, sql)
        finally:
            self.lib.duckdb_disconnect(C.byref(conn))

    def run(self, conn, sql):
        result = DuckResult()
        started = time.perf_counter_ns()
        try:
            if self.lib.duckdb_query(conn, sql.encode(), C.byref(result)):
                raise RuntimeError(self.lib.duckdb_result_error(C.byref(result)).decode())
            rows = []
            columns = self.lib.duckdb_column_count(C.byref(result))
            for row in range(self.lib.duckdb_row_count(C.byref(result))):
                values = []
                for column in range(columns):
                    value = self.lib.duckdb_value_varchar(C.byref(result), column, row)
                    values.append(C.string_at(value).decode() if value else r"\N")
                    self.lib.duckdb_free(value)
                rows.append(values)
            return rows, (time.perf_counter_ns() - started) / 1_000_000
        finally:
            self.lib.duckdb_destroy_result(C.byref(result))


def selected_queries(queries):
    selected = {f"Q{i:02}": queries[i] for i in (4, 18, 20, 28, 29, 33, 42)}
    for name, width in (("Q18", 4), ("Q28", 4), ("Q33", 2)):
        selected[name] = canonical_query(selected[name], name, width)
    return selected


def latency(samples):
    if not samples:
        return {}
    ordered = sorted(samples)
    return {
        "median_ms": statistics.median(ordered),
        "p95_ms": ordered[math.ceil(len(ordered) * .95) - 1],
        "p99_ms": ordered[math.ceil(len(ordered) * .99) - 1],
        "max_ms": ordered[-1],
    }


def exercise(args, disk, report, queries, connect):
    expected = {}
    with connect("reference") as serial:
        for name, sql in queries.items():
            expected[name] = rows_fingerprint(serial(sql)[0])
    report["queries"] = {name: {"sql": sql, "serial_sha256": expected[name]} for name, sql in queries.items()}
    report["concurrency"] = {}
    report["seconds_per_tier"] = args.seconds
    schedule = tuple(queries)
    for size in args.clients:
        disk.check(f"before_{size}_clients")
        started = []
        barrier = threading.Barrier(size, action=lambda: started.append(time.monotonic()))

        def client(number, query):
            results = []
            barrier.wait()
            deadline = started[0] + args.seconds
            while time.monotonic() < deadline and not disk.failure:
                name = schedule[(number + len(results)) % len(schedule)]
                try:
                    rows, elapsed = query(queries[name])
                    match = rows_fingerprint(rows) == expected[name]
                    results.append((name, elapsed, "ok" if match else "result_mismatch", None))
                except RuntimeError as error:
                    results.append((name, None, "query_error", str(error)))
                    break
            return results

        with ExitStack() as sessions, ThreadPoolExecutor(max_workers=size) as pool:
            connections = [sessions.enter_context(connect(f"{size}-{i}")) for i in range(size)]
            jobs = [pool.submit(client, i, query) for i, query in enumerate(connections)]
            batches = [job.result() for job in jobs]
            elapsed = time.monotonic() - started[0]
        rows = [result for batch in batches for result in batch]
        outcomes = Counter(state for _, _, state, _ in rows)
        measurements = [ms for _, ms, state, _ in rows if state == "ok"]
        tier = report["concurrency"][str(size)] = {
            "elapsed_seconds": elapsed,
            "outcomes": dict(outcomes),
            "completed_by_client": [sum(state == "ok" for _, _, state, _ in batch) for batch in batches],
            "queries_per_second": outcomes["ok"] / elapsed,
            "latency": latency(measurements),
            "by_query": {},
            "failures": [{"query": name, "outcome": state, "detail": error}
                         for name, _, state, error in rows if state != "ok"][:20],
        }
        for name in queries:
            samples = [ms for key, ms, state, _ in rows if key == name and state == "ok"]
            tier["by_query"][name] = {"completed": len(samples), **latency(samples)}
        print(f"{size} clients: {dict(outcomes)}, {tier['queries_per_second']:.1f} q/s, "
              f"P95 {tier['latency'].get('p95_ms', float('nan')):.1f} ms", flush=True)
        disk.check(f"after_{size}_clients")
    report["stability_passed"] = all(
        not tier["failures"] and all(tier["completed_by_client"]) for tier in report["concurrency"].values()
    )


def run_prism(psql, root, args, disk, report):
    queries = selected_queries([row["sql"] for row in report["queries"].values()])
    status_sql = "SELECT state,worker_pid,snapshot_rows FROM prism.status WHERE source='hits'::regclass"

    @contextmanager
    def connect(name):
        with Session(psql, root / f"client-{name}.log") as client:
            client.run("SET duckdb.force_execution=off")
            client.run(MODES["prism"])
            yield client.run

    with Session(psql, root / "plan.log") as planner:
        before, _ = planner.run(status_sql)
        planner.run(MODES["prism"])
        report["plans"] = {name: execution_plan(planner, sql) for name, sql in queries.items()}
        if not all(mirror_plan(plan["Plan"]) for plan in report["plans"].values()):
            raise RuntimeError("one or more concurrency queries cannot use the mirror")
        exercise(args, disk, report, queries, connect)
        after, _ = planner.run(status_sql)
        report["worker_unchanged"] = before == after and len(after) == 1 and after[0][0] == "ready"
        report["stability_passed"] &= report["worker_unchanged"]


def run_parquet(args, disk, report, view, queries):
    with DuckDB(args.duckdb_library) as db:
        with db.connect() as admin:
            admin(f"SET threads={args.threads}; SET TimeZone='UTC'")
            admin(f"SET temp_directory={sql_literal(disk.root / 'tmp')}")
            admin(f"SET max_temp_directory_size='{int(args.max_gib - 3)} GiB'")
            admin(view)
            report["duckdb"] = db.version
            report["rows"] = int(admin("SELECT count(*) FROM hits")[0][0][0])
            report["threads"] = int(admin("SELECT current_setting('threads')")[0][0][0])
            if report["rows"] != 10_000_000:
                raise RuntimeError("expected 10,000,000 rows")

        def connect(_name):
            return db.connect()

        exercise(args, disk, report, selected_queries(queries), connect)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("prism", "parquet"))
    parser.add_argument("--pg-bin", type=lambda v: Path(v).resolve())
    parser.add_argument("--duckdb", type=lambda v: Path(v).resolve(), required=True)
    parser.add_argument("--duckdb-library", type=lambda v: Path(v).resolve())
    parser.add_argument("--report", type=lambda v: Path(v).resolve(), required=True)
    parser.add_argument("--source-dir", type=lambda v: Path(v).resolve())
    parser.add_argument("--seconds", type=int, default=30)
    parser.add_argument("--clients", type=int, nargs="+", default=[1, 4, 8, 16])
    parser.set_defaults(shards=10, threads=10, duckdb_threads=10, download_jobs=6, max_gib=32,
                        min_free_gib=64, timeout=120, scratch=Path("/tmp").resolve(), rows=10_000_000,
                        build_manifest=None, measure=False)
    args = parser.parse_args()
    if args.seconds < 1 or min(args.clients) < 1 or len(set(args.clients)) != len(args.clients):
        parser.error("use positive duration and unique positive client counts")
    if args.mode == "prism" and not args.pg_bin:
        parser.error("Prism requires --pg-bin")
    if args.mode == "parquet" and not args.duckdb_library:
        parser.error("Parquet concurrency requires --duckdb-library")
    signal.signal(signal.SIGTERM, terminate)
    signal.signal(signal.SIGINT, terminate)
    if args.mode == "prism":
        main(args, prepare=prepare_clickbench, query=run_prism)
    else:
        clickbench_parquet.main(args, query=run_parquet)
