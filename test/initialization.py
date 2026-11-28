#!/usr/bin/env python3
"""Compare two pg_prism bootstrap readers using the same DuckDB writer and CDC."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

from recovery import Node
from smoke import run, wait_for


HERE = Path(__file__).resolve().parent
REPO = HERE.parent
LOCK = 19002001
PG_CLOCK = "(extract(epoch FROM clock_timestamp() - timestamptz '2000-01-01 00:00+00') * 1000000)::bigint"


def build_worker(args, root):
    source = root / "build"
    source.mkdir()
    shutil.copy(REPO / "Makefile", source)
    shutil.copy(REPO / "VERSION", source)
    shutil.copy(REPO / "pg_prism.control", source)
    (source / "tools").mkdir()
    shutil.copy(REPO / "tools" / "dependencies.sh", source / "tools")
    shutil.copytree(REPO / "src", source / "src", ignore=shutil.ignore_patterns("*.o", "*.bc"))
    shutil.copy(HERE / "initialization_worker.h", source / "src")
    subprocess.run(["patch", "-s", "-p1", "-i", HERE / "initialization_worker.patch"], cwd=source, check=True)
    subprocess.run(["make", "-s", "prism-module", f"PG_CONFIG={args.pg_prefix / 'bin/pg_config'}",
                    f"DUCKDB_INCLUDEDIR={args.duckdb_include}"], cwd=source, check=True)
    installation = root / "pg19"
    shutil.copytree(args.pg_prefix, installation, symlinks=True)
    library_dir = Path(run([installation / "bin/pg_config", "--pkglibdir"]).stdout.strip()).resolve()
    if not library_dir.is_relative_to(installation.resolve()):
        raise RuntimeError(f"copied pg_config reports a library directory outside the experiment: {library_dir}")
    binary = next(path for name in ("pg_prism.so", "pg_prism.dylib") if (path := source / name).is_file())
    shutil.copy(binary, library_dir)
    return installation / "bin"


class ExperimentNode(Node):
    def start(self, mode="heap", snapshot=None):
        env = os.environ | {
            "PRISM_INIT_MODE": mode,
            "PRISM_INIT_DSN": f"host={self.sockets} user=prism_test port=5432 dbname=postgres "
                              "application_name=prism_init_scanner",
        }
        if snapshot:
            env["PRISM_INIT_CSV"] = str(snapshot)
        subprocess.run(self.pg_ctl + ["-l", self.log, "start"], env=env, check=True, capture_output=True)

    def psql(self):
        return [self.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *self.connection, "-d", "postgres"]

    def configure_experiment(self, *, worker=True, audit=False):
        with (self.data / "postgresql.conf").open("a") as config:
            config.write("autovacuum = off\nlog_line_prefix = '%m [%p] %a '\n")
            if not worker:
                config.write("shared_preload_libraries = 'pg_duckdb'\n")
            if audit:
                config.write("log_statement = 'all'\n")


class Session:
    def __init__(self, node):
        self.command = node.psql()

    def __enter__(self):
        self.process = subprocess.Popen(self.command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        return self

    def query(self, sql):
        self.process.stdin.write(sql + "\n")
        self.process.stdin.flush()
        result = self.process.stdout.readline()
        if not result:
            raise RuntimeError(f"psql closed while executing {sql!r}")
        return result.strip()

    def __exit__(self, *_):
        self.process.communicate(timeout=10)


def marker(node, label, *, kick=lambda: None, timeout=30):
    pattern = re.compile(r"LOG:\s+PRISM_INIT_" + label + r" ([^\n]+)")
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        matches = pattern.findall(node.log.read_text())
        if matches:
            return matches[-1]
        kick()
        time.sleep(0.02)
    raise RuntimeError(f"worker did not reach {label}")


def digest(path):
    with path.open("rb") as content:
        return hashlib.file_digest(content, "sha256").hexdigest()


def reference(node, path):
    with path.open("wb") as output:
        subprocess.run(node.psql(), input=b"COPY (SELECT * FROM orders ORDER BY id) TO STDOUT (FORMAT CSV);",
                       stdout=output, check=True, timeout=90)
    return digest(path)


def concurrent_changes(writer, rows):
    commits = []
    for batch in range(20):
        keys = f"(SELECT {1001 + batch} + (i * 4211) % ({rows}-2000) FROM generate_series(1,192) s(i))"
        deleted = f"(SELECT {1301 + batch} + (i * 5881) % ({rows}-2000) FROM generate_series(1,32) s(i))"
        first = rows + 1000 + batch * 48
        commits.append(int(writer.query(f"""
            BEGIN;
            UPDATE orders SET amount = amount - 5 WHERE id IN {keys};
            DELETE FROM orders WHERE id IN {deleted};
            INSERT INTO orders(id,amount) SELECT i, -i FROM generate_series({first},{first + 47}) s(i);
            SAVEPOINT abandoned;
            INSERT INTO orders(id,amount) VALUES (-9,-9);
            ROLLBACK TO abandoned;
            COMMIT;
            SELECT {PG_CLOCK};
        """)))
    return commits


def run_trial(args, root, bindir, *, mode, layout, concurrent, standby=False, audit=False):
    source = ExperimentNode(bindir, args.extension_dir, root / "primary")
    mirror = source
    before = root / "before.csv"
    initial = root / "initial.csv"
    final = root / "final.csv"
    contents = root / "mirror.csv"
    rows = args.rows
    try:
        source.initialize()
        source.configure_experiment(worker=not standby, audit=audit and not standby)
        source.start(mode, initial if not standby else None)
        version = source.pg("SHOW server_version;")
        assert version == "19.0", version
        if layout == "narrow":
            columns = ""
            values = ""
        else:
            columns = ", category integer, payload text"
            values = ", (i % 64)::integer, CASE WHEN i % 13 != 0 THEN repeat(md5(i::text),3) END"
        source.pg(f"""
            CREATE EXTENSION pg_prism CASCADE;
            CREATE TABLE orders(id bigint PRIMARY KEY, amount bigint{columns});
            INSERT INTO orders SELECT i, i*3{values} FROM generate_series(1,{rows}) AS s(i);
            VACUUM ANALYZE orders;
        """)
        expected_initial = reference(source, before)
        heap_bytes = int(source.pg("SELECT pg_relation_size('orders');"))
        database_oid, source_oid = source.pg(
            "SELECT oid,'orders'::regclass::oid FROM pg_database WHERE datname=current_database();"
        ).split("|")
        if standby:
            mirror = ExperimentNode(bindir, args.extension_dir, root / "standby")
            run([bindir / "pg_basebackup", *source.connection, "-D", mirror.data, "-Xs", "-R", "-C",
                 "-S", "prism_physical", "-c", "fast"], timeout=120)
            mirror.configure()
            mirror.configure_experiment(audit=audit)
            mirror.start(mode, initial)

        with Session(mirror) as gate, Session(source) as writer, Session(source) as in_flight:
            gate.query(f"BEGIN; SELECT pg_advisory_xact_lock({LOCK}::bigint);")
            source.pg("INSERT INTO prism.mirrors(source_oid) VALUES ('orders'::regclass);" if standby else
                      "SELECT prism.create_mirror('orders');")
            consistent_point = marker(mirror, "SNAPSHOT", kick=lambda: source.pg("SELECT pg_log_standby_snapshot();"))
            bootstrap_pid = mirror.pg("SELECT worker_pid FROM prism.status;")
            if concurrent:
                # This commit is strictly between the worker's snapshot and its first scan.
                writer.query("BEGIN; INSERT INTO orders(id,amount) VALUES (-1,171); "
                             "UPDATE orders SET amount=-777 WHERE id=1; DELETE FROM orders WHERE id=3; COMMIT; SELECT 1;")
                # Hold this transaction open across the full scan, then commit it.
                in_flight.query("BEGIN; UPDATE orders SET id=-2, amount=-222 WHERE id=2; SELECT 1;")
                if standby:
                    pre_scan_lsn = source.pg("SELECT pg_current_wal_flush_lsn();")
                    wait_for(lambda: mirror.pg(f"SELECT pg_last_wal_replay_lsn() >= '{pre_scan_lsn}';"), "t")
            gate.query("COMMIT; SELECT 1;")
            started = int(marker(mirror, "SCAN"))
            commits = concurrent_changes(writer, rows) if concurrent else []
            ended = int(marker(mirror, "SCANNED", timeout=90))
            elapsed_ms = float(marker(mirror, "END"))
            if concurrent:
                in_flight.query("COMMIT; SELECT 1;")
        end_lsn = source.pg("SELECT pg_current_wal_flush_lsn();")
        role = "standby" if standby else "primary"
        wait_for(lambda: mirror.pg(
            "SELECT COALESCE(state='ready' AND snapshot_complete AND "
            f"applied_lsn >= '{end_lsn}' AND node_role='{role}',false) FROM prism.status;"
        ), "t", timeout=90)
        snapshot_rows, pid = mirror.pg("SELECT snapshot_rows, worker_pid FROM prism.status;").split("|")
        assert pid == bootstrap_pid, (bootstrap_pid, pid)
        assert mirror.pg("SELECT count(*)=1 AND bool_and(confirmed_flush_lsn >= "
                         f"'{end_lsn}') FROM pg_replication_slots WHERE plugin='pg_prism';") == "t"
        expected_final = reference(source, final)
        initial_matches = digest(initial) == expected_initial
        assert initial_matches == (mode != "unpaired"), (mode, expected_initial, digest(initial))
        if mode != "unpaired":
            assert int(snapshot_rows) == rows, (rows, snapshot_rows)
        overlap = sum(started <= when <= ended for when in commits)
        if concurrent:
            assert overlap > 0, (mode, elapsed_ms, commits)

        # The live mirror has an exclusive file owner. Close it before the CLI opens it.
        mirror.stop()
        mirror_file = mirror.mirrors / f"prism_{database_oid}.duckdb"
        run([args.duckdb, "-batch", "-bail", mirror_file, "-c",
             f"COPY (SELECT * FROM prism_mirror.r_{source_oid} ORDER BY id) "
             f"TO '{contents}' (FORMAT CSV, HEADER false);"], timeout=90)
        assert digest(contents) == expected_final, (mode, expected_final, digest(contents))

        scan_workers = None
        if audit and mode != "heap":
            log = mirror.log.read_text()
            events = re.findall(r"\[(\d+)\] prism_init_scanner .*: "
                                r"(SET TRANSACTION SNAPSHOT|COPY .*ctid.*FORMAT .binary)", log)
            readers, imports, missed_import = set(), set(), set()
            for pid, command in events:
                if command.startswith("COPY"):
                    readers.add(pid)
                    if pid not in imports:
                        missed_import.add(pid)
                else:
                    imports.add(pid)
            scan_workers = len(readers)
            assert scan_workers >= 2, (mode, readers)
            assert bool(missed_import) == (mode == "unpaired"), (readers, imports, missed_import)
        return dict(mode=mode, role=role, layout=layout, concurrent=concurrent,
                    rows=rows, heap_bytes=heap_bytes, elapsed_ms=elapsed_ms,
                    overlapping_commits=overlap, snapshot_matches=initial_matches,
                    final_matches=True, scan_connections=scan_workers, consistent_point=consistent_point,
                    final_lsn=end_lsn)
    except Exception:
        for node in (source,) if mirror is source else (source, mirror):
            if node.log.exists():
                print("\n".join(node.log.read_text().splitlines()[-28:]), flush=True)
        raise
    finally:
        mirror.stop()
        source.stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-prefix", type=Path, required=True, help="source-built PG 19.0 with pg_prism installed")
    parser.add_argument("--duckdb", type=Path, required=True)
    parser.add_argument("--duckdb-include", type=Path, required=True)
    parser.add_argument("--extension-dir", type=Path, required=True)
    parser.add_argument("--rows", type=int, default=1_000_000)
    parser.add_argument("--trials", type=int, default=3)
    parser.add_argument("--validation-only", action="store_true")
    parser.add_argument("--benchmark-only", action="store_true")
    args = parser.parse_args()
    for option in ("pg_prefix", "duckdb", "duckdb_include", "extension_dir"):
        setattr(args, option, getattr(args, option).resolve())
    if args.rows < 10_000 or args.trials < 1:
        parser.error("use at least 10,000 rows and one trial")

    def trial(**kwargs):
        with tempfile.TemporaryDirectory(prefix="trial-", dir=work) as directory:
            result = run_trial(args, Path(directory), bindir, **kwargs)
        print(json.dumps(result, sort_keys=True), flush=True)

    with tempfile.TemporaryDirectory(prefix="prism-init-", dir="/tmp") as work:
        bindir = build_worker(args, Path(work))
        if not args.benchmark_only:
            for mode, standby in (("heap", False), ("scanner", False), ("unpaired", False), ("scanner", True)):
                trial(mode=mode, layout="mixed", concurrent=True, standby=standby, audit=True)
        if not args.validation_only:
            for repetition in range(args.trials):
                modes = ("heap", "scanner") if repetition % 2 == 0 else ("scanner", "heap")
                for layout in ("narrow", "mixed"):
                    for concurrent in (False, True):
                        for mode in modes:
                            trial(mode=mode, layout=layout, concurrent=concurrent)


if __name__ == "__main__":
    main()
