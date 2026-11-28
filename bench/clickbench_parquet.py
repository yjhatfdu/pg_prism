#!/usr/bin/env python3
"""Measure the ClickBench SQL with DuckDB querying Parquet files directly."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import csv
import io
import json
import math
from pathlib import Path
import shutil
import signal
import statistics
import tempfile
import time

from clickbench import PARQUET, SQL_URLS, UPSTREAM, digest, parquet_fixture, rows_fingerprint, stage_source
from single_table import DiskBudget, Session, sql_literal, terminate


class DuckDBSession(Session):
    def run(self, sql):
        offset = self.error_log.stat().st_size
        started = time.perf_counter_ns()
        self.process.stdin.write(f"{sql.strip().rstrip(';')};\n.print {self.marker}\n")
        self.process.stdin.flush()
        output = []
        for line in self.process.stdout:
            if line.rstrip() == self.marker:
                elapsed_ms = (time.perf_counter_ns() - started) / 1_000_000
                with self.error_log.open("rb") as log:
                    log.seek(offset)
                    error = log.read().decode("utf-8", errors="replace").strip()
                if error:
                    raise RuntimeError(error)
                return list(csv.reader(io.StringIO("".join(output)))), elapsed_ms
            output.append(line)
        raise RuntimeError("DuckDB closed the connection: " + self.error_log.read_text().strip())


def prepare_sources(args, disk, report):
    folder = disk.root / "source"
    folder.mkdir()
    urls = report["source_urls"]
    for name, url in SQL_URLS.items():
        stage_source(args, disk, folder / name, url)
    shard_names = [f"hits_{number}.parquet" for number in range(0, 100, 100 // args.shards)]
    urls.update({name: f"{PARQUET}/{name}" for name in shard_names})

    def download(name):
        path = folder / name
        stage_source(args, disk, path, urls[name])
        return path

    with ThreadPoolExecutor(max_workers=args.download_jobs) as pool:
        files = []
        for path in pool.map(download, shard_names):
            files.append(path)
            print(f"Staged {len(files)}/{args.shards} shards", flush=True)
    report["parquet_bytes"] = sum(path.stat().st_size for path in files)
    report["source_shas"] = {name: digest(folder / name) for name in urls}
    fixture = parquet_fixture(args, (folder / "create.sql").read_text(), files[0], 0)
    queries = [line.strip().rstrip(";") for line in (folder / "queries.sql").read_text().splitlines() if line.strip()]
    if len(queries) != 43 or any(not query.upper().startswith("SELECT ") for query in queries):
        raise RuntimeError("expected 43 ClickBench SELECT statements")

    paths = ", ".join(sql_literal(file) for file in files)
    key = ("CAST(regexp_extract(filename, 'hits_([0-9]+)[.]parquet$', 1) AS BIGINT) "
           "* 1000000000 + file_row_number + 1")
    view = (f"CREATE VIEW hits AS SELECT {fixture['projection']}, {key} AS prism_hit_id "
            f"FROM read_parquet([{paths}], filename=true, file_row_number=true)")
    return view, queries


def measure(args, disk, report, view, queries):
    cli = [args.duckdb, "-no-agent", "-batch", "-csv", "-noheader", "-nullvalue", r"\N", "-init", "/dev/null"]
    with DuckDBSession(cli, disk.root / "duckdb.log") as db:
        disk.postmaster = db.process
        db.run(f"SET threads = {args.threads}; SET TimeZone = 'UTC'")
        db.run(f"SET temp_directory = {sql_literal(disk.root / 'tmp')}")
        remaining = min(disk.max_bytes - disk.report["peak_allocated_bytes"],
                        shutil.disk_usage(disk.root).free - disk.min_free) // (1024 ** 2)
        if remaining < 128:
            raise RuntimeError("insufficient disk budget for DuckDB temporary files")
        db.run(f"SET max_temp_directory_size = '{remaining - 64} MiB'")
        report["duckdb"] = db.scalar("SELECT version()")
        report["settings"] = dict(db.run(
            "SELECT name, value FROM duckdb_settings() WHERE name IN "
            "('threads','memory_limit','max_temp_directory_size','TimeZone')"
        )[0])
        db.run(view)
        report["rows"] = int(db.scalar("SELECT count(*) FROM hits"))
        expected = 99_997_497 if args.shards == 100 else args.shards * 1_000_000
        if report["rows"] != expected:
            raise RuntimeError(f"expected {expected:,} rows, found {report['rows']:,}")
        print(f"Direct Parquet fixture ready ({report['rows']:,} rows)", flush=True)
        disk.check("fixture_ready")
        for i, query in enumerate(queries):
            name = f"Q{i:02}"
            result = report["queries"][name] = {"sql": query}
            disk.check("before_" + name)
            try:
                result["output_types"] = [kind for _, kind, *_ in db.run(f"DESCRIBE {query}")[0]]
                rows, _ = db.run(query)
                result.update(rows=len(rows), result_sha256=rows_fingerprint(rows))
                for _ in range(2):
                    db.run(query)
                samples = [db.run(query)[1] for _ in range(3)]
                result.update(samples_ms=samples, median_ms=statistics.median(samples), status="measured")
            except RuntimeError as error:
                result.update(status="query_error", error=str(error))
            disk.check("after_" + name)
            print(f"{name}: {result['status']} {result.get('median_ms', '')}", flush=True)


def main(args, *, query=measure):
    if args.report.exists():
        raise SystemExit(f"report already exists: {args.report}")
    args.report.parent.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="prism-parquet-", dir=args.scratch))
    report = {
        "benchmark": "ClickBench direct DuckDB Parquet scans",
        "upstream_commit": UPSTREAM,
        "source_urls": dict(SQL_URLS),
        "scratch_directory": str(root),
        "duckdb_cli": str(args.duckdb),
        "duckdb_cli_sha256": digest(args.duckdb),
        "disk": {"max_gib": args.max_gib, "min_free_gib": args.min_free_gib, "peak_allocated_bytes": 0, "stages": {}},
        "queries": {},
    }
    disk = DiskBudget(root, args, report["disk"])
    error = None
    disk.thread.start()
    try:
        disk.check("before_download")
        view, queries = prepare_sources(args, disk, report)
        query(args, disk, report, view, queries)
    except (Exception, KeyboardInterrupt) as caught:
        error = disk.failure or caught
    finally:
        disk.stop.set()
        disk.thread.join()
        if not disk.postmaster or disk.postmaster.poll() is not None:
            shutil.rmtree(root)
        report["scratch_cleaned"] = not root.exists()
        report["disk"]["volume_available_after_cleanup_bytes"] = shutil.disk_usage(args.scratch).free
        report["status"] = "failed" if error else "passed"
        if error:
            report["error"] = str(error) or type(error).__name__
        with args.report.open("x") as output:
            json.dump(report, output, ensure_ascii=False, indent=2)
            output.write("\n")
    if error:
        raise SystemExit(f"{report['error']} (details in {args.report})")
    print(f"Report: {args.report}", flush=True)


if __name__ == "__main__":
    def path(value):
        return Path(value).resolve()

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--duckdb", required=True, type=path)
    parser.add_argument("--report", required=True, type=path)
    parser.add_argument("--source-dir", type=path)
    parser.add_argument("--shards", type=int, choices=(1, 5, 10, 50, 100), default=1)
    parser.add_argument("--threads", type=int, default=10)
    parser.add_argument("--download-jobs", type=int, default=6)
    parser.add_argument("--scratch", type=path, default=Path("/tmp").resolve())
    parser.add_argument("--max-gib", type=float, default=32)
    parser.add_argument("--min-free-gib", type=float, default=64)
    parser.add_argument("--timeout", type=int, default=1800, help="DuckDB fixture metadata query timeout in seconds")
    args = parser.parse_args()
    if (not args.scratch.is_dir() or min(args.threads, args.download_jobs, args.timeout) < 1
            or not math.isfinite(args.max_gib) or args.max_gib <= 0
            or not math.isfinite(args.min_free_gib) or args.min_free_gib < 0):
        parser.error("use positive budgets and runtime limits, and an existing scratch directory")
    signal.signal(signal.SIGINT, terminate)
    signal.signal(signal.SIGTERM, terminate)
    main(args)
