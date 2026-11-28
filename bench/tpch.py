#!/usr/bin/env python3
"""Compare PostgreSQL and Prism on the 22 DuckDB TPC-H workload queries."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import re
import signal
import time

from clickbench import measure_result, query_auto_routing, verify_query
from single_table import MODES, Session, SQLFailure, command, main, prepare_server, sql_literal, terminate, wait_for


TABLES = ("region", "nation", "part", "supplier", "partsupp", "customer", "orders", "lineitem")


def prepare_tpch(admin, args, disk, report):
    prepare_server(admin, args, report)
    source = disk.root / "source"
    source.mkdir()
    schema_root = args.upstream / "scripts" / "tpch" / "schemas"
    schema_name = "create-schema-pk.sql" if args.pk_only else "create-schema.sql"
    schema = (schema_root / schema_name).read_text()
    ddl = re.sub(r"\bchar(?=\()", "varchar", schema, flags=re.IGNORECASE)
    query_root = args.upstream / "third_party" / "duckdb" / "extension" / "tpch" / "dbgen" / "queries"
    report["benchmark"] = "TPC-H workload on PostgreSQL and Prism"
    report["scale_factor"] = args.scale_factor
    report["fixture"] = {
        "schema_source": schema_name,
        "schema_sql": ddl,
        "pg_duckdb_commit": command("git", "-C", args.upstream, "rev-parse", "HEAD"),
        "duckdb_commit": command("git", "-C", args.upstream / "third_party" / "duckdb", "rev-parse", "HEAD"),
        "duckdb_generator": command(args.duckdb, "--version"),
        "tables": {},
    }
    with args.tpch_extension.open("rb") as extension:
        report["fixture"]["tpch_extension_sha256"] = hashlib.file_digest(extension, "sha256").hexdigest()
    report["queries"] = {
        f"Q{i:02d}": {"sql": (query_root / f"q{i:02d}.sql").read_text().strip().rstrip(";"),
                     "status": "checking"}
        for i in range(1, 23)
    }
    exports = "".join(
        f"COPY {table} TO {sql_literal(source / (table + '.csv'))} (FORMAT CSV, HEADER false);\n"
        for table in TABLES
    )
    started = time.perf_counter()
    command(args.duckdb, "-no-agent", "-batch", "-bail", "-init", "/dev/null", "-c",
            f"LOAD {sql_literal(args.tpch_extension)};\nCALL dbgen(sf = {args.scale_factor});\n{exports}",
            timeout=args.timeout)
    report["fixture"]["generate_and_export_ms"] = (time.perf_counter() - started) * 1000
    disk.check("after_generate")
    print(f"TPC-H SF {args.scale_factor:g}: generated {len(TABLES)} input tables", flush=True)

    admin.run(ddl)
    for table in TABLES:
        path = source / (table + ".csv")
        started = time.perf_counter()
        admin.run(f"COPY {table} FROM {sql_literal(path)} WITH (FORMAT csv)")
        report["fixture"]["tables"][table] = {
            "csv_bytes": path.stat().st_size,
            "copy_ms": (time.perf_counter() - started) * 1000,
        }
        path.unlink()
        disk.check("loaded_" + table)
        print(f"Loaded {table} in {report['fixture']['tables'][table]['copy_ms'] / 1000:.2f}s", flush=True)
    admin.run("ANALYZE")
    counts = dict(admin.run(" UNION ALL ".join(
        f"SELECT '{table}',count(*) FROM {table}" for table in TABLES
    ))[0])
    for table in TABLES:
        count = int(counts[table])
        if count <= 0:
            raise RuntimeError(f"expected nonempty TPC-H table {table}")
        report["fixture"]["tables"][table]["rows"] = count
    report["rows"] = int(counts["lineitem"])
    disk.check("after_load")

    lsn = admin.scalar("SELECT pg_current_wal_flush_lsn()")
    started = time.perf_counter()
    admin.run("BEGIN; " + "".join(f"SELECT prism.create_mirror('{table}'); " for table in TABLES) + "COMMIT")
    wait_for(lambda: admin.scalar("SELECT count(*) FROM prism.status WHERE state='ready'") == str(len(TABLES)),
             args.timeout, disk, "all TPC-H mirrors ready")
    wait_for(lambda: admin.scalar(f"SELECT prism.wait_until_applied('{lsn}', 500)") == "t",
             args.timeout, disk, "TPC-H mirror WAL watermark")
    ready_ms = (time.perf_counter() - started) * 1000
    disk.check("after_mirror")
    snapshot_rows = dict(admin.run("SELECT source::text,snapshot_rows FROM prism.status")[0])
    if snapshot_rows != counts:
        raise RuntimeError(f"unexpected mirror row counts: {snapshot_rows}")
    report["server"]["settings"]["effective_wal_level"] = admin.scalar("SHOW effective_wal_level")
    thread_counts = re.findall(r"pg_prism DuckDB threads for database \d+: (\d+)",
                               (disk.root / "postgres.log").read_text())
    if not thread_counts or int(thread_counts[-1]) != args.duckdb_threads:
        raise RuntimeError("the mirror's effective thread count does not match its configuration")
    report["server"]["duckdb_threads"] = int(thread_counts[-1])
    for table, heap, total, checkpointed in admin.run(
        "SELECT source::text,pg_relation_size(source),pg_total_relation_size(source),"
        "checkpointed_data_bytes FROM prism.table_disk_usage"
    )[0]:
        report["fixture"]["tables"][table].update(
            heap_bytes=int(heap), heap_and_indexes_bytes=int(total),
            checkpointed_mirror_bytes=None if checkpointed == r"\N" else int(checkpointed))
    report["data"] = {
        "lineitem_rows": report["rows"],
        "copy_ms": sum(row["copy_ms"] for row in report["fixture"]["tables"].values()),
        "initial_mirror_ready_ms": ready_ms,
        "source_lsn": lsn,
        "heap_and_indexes_bytes": sum(row["heap_and_indexes_bytes"] for row in report["fixture"]["tables"].values()),
        "duckdb_files": json.loads(admin.scalar("SELECT row_to_json(d) FROM prism.disk_usage d")),
    }
    print(f"TPC-H SF {args.scale_factor:g}: {report['rows']:,} lineitem rows, {len(TABLES)} mirrors ready", flush=True)


def query_tpch(psql, root, args, disk, report):
    if args.auto_route:
        query_auto_routing(psql, root, args, disk, report, "SELECT count(*) FROM region")
        return
    with Session(psql, root / "pg.log") as pg, Session(psql, root / "prism.log") as prism, \
            Session(psql, root / "fallback.log") as fallback:
        for client in (pg, prism, fallback):
            client.run("SET duckdb.force_execution=off")
        pg.run(MODES["pg"])
        prism.run(MODES["prism"])
        fallback.run("SET prism.enabled=on; SET prism.require_mirror=off")
        for name, q in report["queries"].items():
            verify_query(pg, prism, fallback, name, q)
            disk.check("verified_" + name)
            print(f"{name}: {q['status']} ({q.get('pg_rows', '?')} rows)", flush=True)
            if args.measure and q["status"] != "native_error":
                try:
                    measure_result(pg, prism, q)
                except SQLFailure as error:
                    q["measurement_error"] = str(error)
                disk.check("measured_" + name)
                print(f"{name}: measured {q.get('median_ms', {})}", flush=True)
    report["mirror_plan_count"] = sum(bool(q.get("routed")) for q in report["queries"].values())
    failed = [name for name, q in report["queries"].items()
              if not (q["status"] == "verified" or q.get("deterministic_match")) or "measurement_error" in q]
    if failed:
        raise RuntimeError("TPC-H check failed for " + ", ".join(failed))


if __name__ == "__main__":
    def path(value):
        return Path(value).resolve()

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", required=True, type=path)
    parser.add_argument("--duckdb", required=True, type=path)
    parser.add_argument("--upstream", required=True, type=path, help="pg_duckdb checkout with its DuckDB submodule")
    parser.add_argument("--tpch-extension", required=True, type=path)
    parser.add_argument("--scale-factor", type=float, choices=(0.01, 0.1, 1, 3), required=True)
    parser.add_argument("--pk-only", action="store_true", help="use the upstream primary-key-only schema")
    parser.add_argument("--report", required=True, type=path)
    parser.add_argument("--scratch", type=path, default=Path("/tmp").resolve())
    parser.add_argument("--max-gib", type=float, default=32)
    parser.add_argument("--min-free-gib", type=float, default=64)
    parser.add_argument("--timeout", type=int, default=1800)
    parser.add_argument("--duckdb-threads", type=int, default=10)
    parser.add_argument("--measure", action="store_true")
    parser.add_argument("--auto-route", action="store_true", help="time native PG, forced mirrors, and automatic routing")
    parser.set_defaults(rows=None, build_manifest=None)
    args = parser.parse_args()
    if not args.scratch.is_dir() or args.timeout < 1 or args.duckdb_threads < 1:
        parser.error("use an existing scratch directory and positive timeout and thread count")
    if (not math.isfinite(args.max_gib) or args.max_gib <= 0
            or not math.isfinite(args.min_free_gib) or args.min_free_gib < 0):
        parser.error("use a positive tier budget and a nonnegative free-space limit")
    signal.signal(signal.SIGINT, terminate)
    signal.signal(signal.SIGTERM, terminate)
    main(args, prepare=prepare_tpch, query=query_tpch)
