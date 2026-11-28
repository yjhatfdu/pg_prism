#!/usr/bin/env python3
"""Verify or measure one synthetic single-table tier in a disposable PG 19 cluster."""

import argparse
import csv
import hashlib
import io
import json
import math
import os
from pathlib import Path
import platform
import re
import shutil
import signal
import statistics
import subprocess
import tempfile
import threading
import time
import uuid


GIB = 1024 ** 3
DISK_INTERVAL = 2
MODES = {
    "pg": "SET prism.enabled=off; SET prism.require_mirror=off",
    "prism": "SET prism.enabled=on; SET prism.require_mirror=on",
}
MIRROR_EXECUTION = "Shared DuckDB via pg_duckdb and Quack"
BASE_FIELDS = (
    ("id", "bigint PRIMARY KEY", "id"),
    ("group_id", "integer NOT NULL", "(id % 1024)::integer"),
    ("amount", "integer NOT NULL", "((id * 48271) % 100000)::integer"),
)
METRIC_NAMES = tuple(f"metric_{i:02}" for i in range(1, 17))
WIDE_FIELDS = (
    ("event_day", "date NOT NULL", "DATE '2026-01-01' + ((id * 17) % 90)::integer"),
    ("event_ts", "timestamp NOT NULL",
     "TIMESTAMP '2026-01-01' + ((id * 17) % 90) * INTERVAL '1 day' "
     "+ ((id * 4211) % 86400) * INTERVAL '1 second'"),
    ("account_id", "bigint NOT NULL", "(id * 37 + id / 897) % 200000"),
    ("campaign_id", "integer NOT NULL", "((id * 13 + id / 17) % 2313)::integer"),
    ("product_id", "integer NOT NULL", "((id * 29 + id / 19) % 13841)::integer"),
    ("country", "text NOT NULL",
     "(ARRAY['CN','DE','GB','IN','JP','SG','US','VN'])[(id / 7 % 8 + 1)::integer]"),
    ("device", "text NOT NULL", "(ARRAY['desktop','mobile','tablet'])[(id / 13 % 3 + 1)::integer]"),
    ("channel", "text NOT NULL",
     "(ARRAY['direct','email','search','social','affiliate'])[(id / 23 % 5 + 1)::integer]"),
    ("event_type", "text NOT NULL", "(ARRAY['view','cart','checkout','purchase'])[(id % 4 + 1)::integer]"),
    ("url_path", "text NOT NULL", "'/catalog/product/' || ((id * 53) % 20779)::text"),
    ("session_key", "text NOT NULL", "md5((id / 4)::text)"),
    ("referrer", "text",
     "CASE WHEN id % 7 <> 0 THEN 'https://campaign' || (id / 19 % 89)::text || '.example/' END"),
    ("is_paid", "boolean NOT NULL", "id % 7 IN (1, 3, 6)"),
    ("revenue", "numeric(12,2) NOT NULL", "(((id * 53 + id / 97) % 250000)::numeric / 100)::numeric(12,2)"),
    ("cost", "numeric(12,2) NOT NULL", "(((id * 31 + id / 101) % 180000)::numeric / 100)::numeric(12,2)"),
    ("request_tag", "varchar(48)", "CASE WHEN id % 5 = 0 THEN 'experiment-' || (id / 13 % 313)::text END"),
) + tuple((name, "integer NOT NULL", f"((id * {11 + i * 6} + id / {31 + i}) % {2003 + 101 * i})::integer")
          for i, name in enumerate(METRIC_NAMES, 1))
REPO = Path(__file__).resolve().parents[1]
ENV = {key: value for key, value in os.environ.items() if not key.startswith("PG")}
interruption = None


def sql_literal(value):
    return "'" + str(value).replace("'", "''") + "'"


def command(*args, timeout=60):
    result = subprocess.run(args, env=ENV, capture_output=True, text=True, timeout=timeout)
    if result.returncode:
        raise RuntimeError(f"{args[0]} exited with {result.returncode}: {result.stderr.strip()}")
    return result.stdout.strip()


class SQLFailure(RuntimeError):
    def __init__(self, state, detail):
        self.state = state
        super().__init__(f"{state}: {detail}")


class Session:
    def __init__(self, psql, error_log):
        self.psql = psql
        self.error_log = error_log
        self.marker = "prism_bench_" + uuid.uuid4().hex

    def __enter__(self):
        self.errors = self.error_log.open("w+b")
        try:
            self.process = subprocess.Popen(self.psql, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                            stderr=self.errors, text=True, encoding="utf-8", env=ENV)
        except BaseException:
            self.errors.close()
            raise
        return self

    def __exit__(self, *_):
        try:
            if self.process.poll() is None:
                self.process.terminate()
            try:
                self.process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
        finally:
            self.process.stdin.close()
            self.process.stdout.close()
            self.errors.close()

    def run(self, sql):
        offset = self.error_log.stat().st_size
        started = time.perf_counter_ns()
        self.process.stdin.write(f"{sql.strip().rstrip(';')};\n\\echo {self.marker} :SQLSTATE\n")
        self.process.stdin.flush()
        output = []
        for line in self.process.stdout:
            if line.startswith(self.marker + " "):
                elapsed_ms = (time.perf_counter_ns() - started) / 1_000_000
                state = line.split()[1]
                if state != "00000":
                    with self.error_log.open("rb") as log:
                        log.seek(offset)
                        raise SQLFailure(state, log.read().decode("utf-8", errors="replace").strip())
                return list(csv.reader(io.StringIO("".join(output)))), elapsed_ms
            output.append(line)
        raise RuntimeError("psql closed the connection: " + self.error_log.read_text().strip())

    def scalar(self, sql):
        rows, _ = self.run(sql)
        return rows[0][0]


class DiskBudget:
    def __init__(self, root, args, report):
        self.root = root
        self.max_bytes = int(args.max_gib * GIB)
        self.min_free = int(args.min_free_gib * GIB)
        self.report = report
        self.postmaster = None
        self.failure = None
        self.stop = threading.Event()
        self.lock = threading.Lock()
        self.thread = threading.Thread(target=self.monitor)

    def sample(self, stage=None):
        with self.lock:
            sample = {
                "allocated_bytes": allocated_bytes(self.root),
                "volume_available_bytes": shutil.disk_usage(self.root).free,
            }
            self.report["peak_allocated_bytes"] = max(self.report["peak_allocated_bytes"],
                                                      sample["allocated_bytes"])
            if stage:
                self.report["stages"][stage] = sample
            if sample["allocated_bytes"] >= self.max_bytes:
                raise RuntimeError("tier exceeded the allocated disk budget")
            if sample["volume_available_bytes"] <= self.min_free:
                raise RuntimeError("volume available space reached its lower limit")

    def monitor(self):
        while not self.stop.wait(DISK_INTERVAL):
            try:
                if interruption:
                    raise RuntimeError(interruption)
                self.sample()
            except Exception as error:
                self.failure = error
                if self.postmaster:
                    self.postmaster.send_signal(signal.SIGINT)
                return

    def check(self, stage):
        if interruption:
            raise RuntimeError(interruption)
        self.sample(stage)
        if self.failure:
            raise self.failure


def allocated_bytes(root):
    total = root.stat().st_blocks
    for directory, subdirs, files in os.walk(root):
        for name in subdirs + files:
            try:
                total += (Path(directory) / name).lstat().st_blocks
            except FileNotFoundError:
                # WAL segments and temporary files can disappear during a sample.
                continue
    return total * 512


def initialise(args, root, disk):
    data = root / "data"
    sockets = root / "s"
    sockets.mkdir(mode=0o700)
    command(args.pg_bin / "initdb", "-D", data, "-U", "prism_bench",
            "-A", "trust", "--no-locale", "-E", "UTF8")
    with (data / "postgresql.conf").open("a") as config:
        config.write(
            "\nlisten_addresses = ''\n"
            f"unix_socket_directories = {sql_literal(sockets)}\n"
            "shared_preload_libraries = 'pg_duckdb,pg_prism'\n"
            "autovacuum = off\n"
            "timezone = 'UTC'\n"
            "datestyle = 'ISO, YMD'\n"
            f"statement_timeout = '{args.timeout}s'\n"
        )
        if args.duckdb_threads is not None:
            config.write(f"prism.duckdb_threads = {args.duckdb_threads}\n")
    disk.check("after_initdb")
    with (root / "postgres.log").open("wb") as log:
        disk.postmaster = subprocess.Popen([args.pg_bin / "postgres", "-D", data],
                                           stdout=log, stderr=log, env=ENV, start_new_session=True)
    connection = ["-h", sockets, "-p", "5432", "-U", "prism_bench", "-d", "postgres"]
    wait_for(lambda: subprocess.run([args.pg_bin / "pg_isready", *connection],
                                   env=ENV, stdout=subprocess.DEVNULL).returncode == 0,
             30, disk, "PostgreSQL startup")
    return [args.pg_bin / "psql", *connection, "-Xqt", "--csv", "-P", r"null=\N",
            "-v", "VERBOSITY=verbose", "-v", "ON_ERROR_STOP=off"]


def wait_for(check, timeout, disk, description):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if interruption:
            raise RuntimeError(interruption)
        if disk.failure:
            raise disk.failure
        if disk.postmaster and disk.postmaster.poll() is not None:
            raise RuntimeError("PostgreSQL exited while waiting for " + description)
        if check():
            return
        time.sleep(0.2)
    raise RuntimeError("timeout waiting for " + description)


def sql_queries(rows, wide):
    first_id = min(500001, max(1, rows - 99))
    key_range = f"WHERE id BETWEEN {first_id} AND {first_id + 99} ORDER BY id"
    queries = {
        "count": "SELECT count(*) FROM bench_events",
        "full_scan": "SELECT count(*), sum(amount) FROM bench_events",
        "group_filter": "SELECT count(*), sum(amount) FROM bench_events WHERE group_id < 10",
        "group_top20": "SELECT group_id, count(*) AS n, sum(amount) AS total FROM bench_events "
                       "GROUP BY group_id ORDER BY total DESC, group_id LIMIT 20",
        "primary_key_range": f"SELECT id, amount FROM bench_events {key_range}",
    }
    if wide:
        sums = ", ".join(f"sum({name})" for name in ("revenue", "cost", *METRIC_NAMES))
        queries.update(
            wide_measures=f"SELECT count(*), {sums} FROM bench_events",
            wide_group="SELECT event_day, country, device, count(*), sum(revenue) AS total "
                       "FROM bench_events WHERE is_paid GROUP BY event_day, country, device "
                       "ORDER BY total DESC, event_day, country, device LIMIT 20",
            wide_primary_key_range=f"SELECT * FROM bench_events {key_range}",
        )
    return queries


def prepare_server(admin, args, report):
    admin.run("CREATE EXTENSION pg_prism CASCADE")
    pg_version = admin.scalar("SHOW server_version")
    if pg_version.split(".")[0] != "19":
        raise RuntimeError(f"expected PostgreSQL 19, found {pg_version}")
    report["server"] = {
        "postgresql": admin.scalar("SELECT version()"),
        "duckdb": admin.scalar("SELECT * FROM duckdb.query('SELECT version()')"),
        "extensions": dict(admin.run(
            "SELECT extname, extversion FROM pg_extension WHERE extname IN ('pg_prism','pg_duckdb')"
        )[0]),
        "collation": admin.scalar("SELECT datcollate FROM pg_database WHERE datname=current_database()"),
        "settings": dict(admin.run(
            "SELECT lower(name), current_setting(name) FROM pg_settings WHERE lower(name) IN "
            "('timezone','datestyle','wal_level','shared_buffers','work_mem','max_parallel_workers_per_gather',"
            "'prism.duckdb_threads')"
        )[0]),
    }
    thread_setting = report["server"]["settings"].get("prism.duckdb_threads")
    if args.duckdb_threads is not None and thread_setting != str(args.duckdb_threads):
        raise RuntimeError("this PostgreSQL installation did not accept --duckdb-threads")


def prepare_data(admin, args, disk, report):
    prepare_server(admin, args, report)
    fields = BASE_FIELDS + WIDE_FIELDS if args.wide else BASE_FIELDS
    columns = ", ".join(f"{name} {type_name}" for name, type_name, _ in fields)
    values = ", ".join(value for _, _, value in fields)
    create_sql = f"CREATE TABLE bench_events({columns})"
    insert_sql = (f"INSERT INTO bench_events SELECT {values} "
                  f"FROM generate_series(1::bigint, {args.rows}::bigint) AS g(id)")
    report["fixture"] = {
        "layout": "wide" if args.wide else "narrow",
        "column_count": len(fields),
        "create_sql": create_sql,
        "insert_sql": insert_sql,
    }
    admin.run(create_sql)
    _, load_ms = admin.run(insert_sql)
    finish_data(admin, args, disk, report, "bench_events", args.rows, load_ms)


def finish_data(admin, args, disk, report, table, expected_rows, load_ms):
    admin.run(f"ANALYZE {table}")
    loaded = int(admin.scalar(f"SELECT count(*) FROM {table}"))
    if loaded != expected_rows:
        raise RuntimeError(f"expected {expected_rows} source rows, found {loaded}")
    report["rows"] = loaded
    disk.check("after_load")
    lsn = admin.scalar("SELECT pg_current_wal_flush_lsn()")
    started = time.monotonic()
    source = sql_literal(table)
    admin.run(f"SELECT prism.create_mirror({source})")
    wait_for(lambda: admin.scalar(
        f"SELECT count(*) FROM prism.status WHERE source={source}::regclass AND state='ready'"
    ) == "1", args.timeout, disk, "mirror ready")
    wait_for(lambda: admin.scalar(f"SELECT prism.wait_until_applied('{lsn}', 500)") == "t",
             args.timeout, disk, "mirror WAL watermark")
    mirror_ready_ms = (time.monotonic() - started) * 1000
    disk.check("after_mirror")
    report["server"]["settings"]["effective_wal_level"] = admin.scalar("SHOW effective_wal_level")
    thread_setting = report["server"]["settings"].get("prism.duckdb_threads")
    if thread_setting is not None:
        matches = re.findall(r"pg_prism DuckDB threads for database \d+: (\d+)",
                             (disk.root / "postgres.log").read_text())
        if not matches or int(matches[-1]) < 1 or thread_setting not in {"0", matches[-1]}:
            raise RuntimeError("the mirror's effective DuckDB thread count does not match its configuration")
        report["server"]["duckdb_threads"] = int(matches[-1])
    report["data"] = {
        "rows": loaded,
        "mirrored_snapshot_rows": int(admin.scalar("SELECT snapshot_rows FROM prism.status")),
        "source_lsn": lsn,
        "heap_bytes": int(admin.scalar(f"SELECT pg_relation_size({source})")),
        "heap_and_indexes_bytes": int(admin.scalar(f"SELECT pg_total_relation_size({source})")),
        "duckdb_files": json.loads(admin.scalar("SELECT row_to_json(d) FROM prism.disk_usage d")),
        "duckdb_checkpointed_table_bytes": admin.scalar(
            f"SELECT to_json(checkpointed_data_bytes) FROM prism.table_disk_usage WHERE source={source}::regclass"
        ),
    }
    raw_bytes = report["data"]["duckdb_checkpointed_table_bytes"]
    report["data"]["duckdb_checkpointed_table_bytes"] = None if raw_bytes == r"\N" else int(raw_bytes)
    if args.measure:
        report["data"]["insert_ms"] = load_ms
        report["data"]["initial_mirror_ready_ms"] = mirror_ready_ms


def execution_plan(client, sql, analyze=False):
    options = "ANALYZE, FORMAT JSON" if analyze else "FORMAT JSON"
    return json.loads(client.scalar(f"EXPLAIN ({options}) {sql}"))[0]


def mirror_plan(plan):
    return (plan.get("Custom Plan Provider") == "PrismMirrorScan"
            and plan.get("Execution") == MIRROR_EXECUTION)


def run_queries(psql, root, args, disk, report):
    with Session(psql, root / "pg.log") as pg, Session(psql, root / "prism.log") as prism:
        clients = {"pg": pg, "prism": prism}
        for mode, client in clients.items():
            client.run("SET duckdb.force_execution=off")
            client.run(MODES[mode])
        for name, sql in sql_queries(args.rows, args.wide).items():
            result = report["queries"][name] = {"sql": sql, "status": "checking"}
            try:
                result["pg_plan"] = execution_plan(pg, sql)
                result["prism_plan"] = execution_plan(prism, sql)
                native = pg.run(sql)[0]
                mirrored = prism.run(sql)[0]
            except SQLFailure as error:
                result.update(status="query_error", sqlstate=error.state, error=str(error))
                continue
            if mirror_plan(result["pg_plan"]["Plan"]) or not mirror_plan(result["prism_plan"]["Plan"]):
                result["status"] = "wrong_route"
                continue
            if mirrored != native:
                result.update(status="result_mismatch", pg_rows=native, prism_rows=mirrored)
                continue
            result.update(status="verified", result_rows=len(native), result=native)
            disk.check("verified_" + name)
            print(f"{name}: verified", flush=True)
        if any(result["status"] != "verified" for result in report["queries"].values()):
            raise RuntimeError("one or more queries failed route or result verification")
        if args.measure:
            measure_queries(psql, root, clients, report["queries"], disk)


def measure_queries(psql, root, clients, queries, disk):
    for name, result in queries.items():
        sql = result["sql"]
        with Session(psql, root / "fresh_prism.log") as fresh:
            fresh.run("SET duckdb.force_execution=off")
            fresh.run(MODES["prism"])
            result["first_mirror_query_ms"] = fresh.run(sql)[1]
        for _ in range(2):
            for client in clients.values():
                client.run(sql)
        pairs = []
        for pair in range(7):
            order = ("pg", "prism") if pair % 2 == 0 else ("prism", "pg")
            pairs.append({mode: clients[mode].run(sql)[1] for mode in order})
        medians = {mode: statistics.median(pair[mode] for pair in pairs) for mode in MODES}
        ranges = {mode: [min(pair[mode] for pair in pairs), max(pair[mode] for pair in pairs)]
                  for mode in MODES}
        result.update(pairs_ms=pairs, median_ms=medians,
                      range_ms=ranges, speedup=medians["pg"] / medians["prism"])
        if name in {"full_scan", "group_top20", "wide_measures", "wide_group"}:
            result["profiles"] = {mode: execution_plan(client, sql, analyze=True)
                                  for mode, client in clients.items()}
        disk.check("measured_" + name)


def stop_postmaster(postmaster):
    if postmaster and postmaster.poll() is None:
        postmaster.send_signal(signal.SIGINT)
        try:
            postmaster.wait(timeout=30)
        except subprocess.TimeoutExpired:
            postmaster.send_signal(signal.SIGQUIT)
            postmaster.wait(timeout=15)


def module_digest(lib, name):
    for suffix in (".so", ".dylib"):
        path = lib / (name + suffix)
        if path.is_file():
            with path.open("rb") as binary:
                return hashlib.file_digest(binary, "sha256").hexdigest()
    raise RuntimeError(f"could not find {name} in {lib}")


def main(args, *, prepare=prepare_data, query=run_queries):
    if args.report.exists():
        raise SystemExit(f"report already exists: {args.report}")
    args.report.parent.mkdir(parents=True, exist_ok=True)
    lib = Path(command(args.pg_bin / "pg_config", "--pkglibdir"))
    binaries = {name: module_digest(lib, name) for name in ("pg_duckdb", "pg_prism")}
    report = {
        "mode": "measure" if args.measure else "verify-only",
        "rows": args.rows,
        "host": platform.platform(),
        "pg_bin": str(args.pg_bin),
        "pg_configure": command(args.pg_bin / "pg_config", "--configure"),
        "module_sha256": binaries,
        "checkout_commit": command("git", "-C", REPO, "rev-parse", "HEAD"),
        "checkout_dirty": bool(command("git", "-C", REPO, "status", "--porcelain")),
        "disk": {"peak_allocated_bytes": 0, "stages": {}, "sample_interval_seconds": DISK_INTERVAL,
                 "max_gib": args.max_gib, "min_free_gib": args.min_free_gib},
        "queries": {},
    }
    if args.build_manifest:
        report["installation_build"] = json.loads(args.build_manifest.read_text())
    root = Path(tempfile.mkdtemp(prefix="prism-bench-", dir=args.scratch))
    report["scratch_directory"] = str(root)
    disk = DiskBudget(root, args, report["disk"])
    error = None
    try:
        disk.check("before_initdb")
        disk.thread.start()
        psql = initialise(args, root, disk)
        with Session(psql, root / "admin.log") as admin:
            prepare(admin, args, disk, report)
        query(psql, root, args, disk, report)
        disk.check("before_stop")
    except (Exception, KeyboardInterrupt) as caught:
        error = disk.failure or (RuntimeError(interruption) if interruption else caught)
    finally:
        disk.stop.set()
        if disk.thread.ident is not None:
            disk.thread.join()
        try:
            stop_postmaster(disk.postmaster)
            disk.sample("after_stop")
        except Exception as caught:
            error = error or caught
        if not disk.postmaster or disk.postmaster.poll() is not None:
            if error and (root / "postgres.log").exists():
                report["postgres_log_tail"] = (root / "postgres.log").read_text(errors="replace").splitlines()[-18:]
            shutil.rmtree(root)
        report["scratch_cleaned"] = not root.exists()
        report["disk"]["volume_available_after_cleanup_bytes"] = shutil.disk_usage(args.scratch).free
        if interruption and not error:
            error = RuntimeError(interruption)
        report["status"] = "failed" if error else "passed"
        if error:
            report["error"] = str(error) or type(error).__name__
        with args.report.open("x") as output:
            json.dump(report, output, ensure_ascii=False, indent=2)
            output.write("\n")
    if error:
        raise SystemExit(f"{report['error']} (details in {args.report})")
    print(f"{report['mode']} passed; report: {args.report}")


def terminate(signum, _frame):
    global interruption
    interruption = f"received {signal.Signals(signum).name}"


if __name__ == "__main__":
    def path(value):
        return Path(value).resolve()

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", required=True, type=path, help="source-built PostgreSQL 19 bin directory")
    parser.add_argument("--rows", required=True, type=int)
    parser.add_argument("--report", required=True, type=path, help="new JSON path outside scratch data")
    parser.add_argument("--build-manifest", type=path, help="JSON provenance for the installed benchmark build")
    parser.add_argument("--duckdb-threads", type=int, help="threads per mirror worker (0 uses DuckDB's default)")
    parser.add_argument("--wide", action="store_true", help="use a 35-column fact table and extra wide-read queries")
    parser.add_argument("--scratch", type=path, default=Path("/tmp").resolve())
    parser.add_argument("--max-gib", type=float, default=32, help="tier allocation budget")
    parser.add_argument("--min-free-gib", type=float, default=64, help="minimum available volume space")
    parser.add_argument("--timeout", type=int, default=1800, help="SQL and mirror readiness timeout in seconds")
    parser.add_argument("--measure", action="store_true", help="record two warmups and seven timed pairs")
    options = parser.parse_args()
    if not 1 <= options.rows <= 100_000_000:
        parser.error("--rows must be between 1 and 100,000,000")
    if options.duckdb_threads is not None and not 0 <= options.duckdb_threads <= 2**31 - 1:
        parser.error("--duckdb-threads must be a nonnegative 32-bit integer")
    if (not math.isfinite(options.max_gib) or options.max_gib <= 0
            or not math.isfinite(options.min_free_gib) or options.min_free_gib < 0 or options.timeout < 1):
        parser.error("use finite disk limits, a positive tier budget and timeout, and a nonnegative free-space limit")
    if not options.scratch.is_dir():
        parser.error("--scratch must be an existing directory")
    signal.signal(signal.SIGINT, terminate)
    signal.signal(signal.SIGTERM, terminate)
    main(options)
