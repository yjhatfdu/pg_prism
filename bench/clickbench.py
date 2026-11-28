#!/usr/bin/env python3
"""Measure ClickBench's PostgreSQL queries on selected Parquet shards."""

import argparse
from collections import Counter
import csv
import hashlib
import io
import json
import math
from pathlib import Path
import re
import shutil
import signal
import statistics
import subprocess
import time

from single_table import (
    ENV, MODES, Session, SQLFailure, command, execution_plan, finish_data, main,
    mirror_plan, prepare_server, sql_literal, terminate,
)


UPSTREAM = "b243c0a2064f26b0eaba19af089d1d3f7f25f964"
POSTGRESQL = f"https://raw.githubusercontent.com/ClickHouse/ClickBench/{UPSTREAM}/postgresql"
PARQUET = "https://datasets.clickhouse.com/hits_compatible/athena_partitioned"
SQL_URLS = {"create.sql": f"{POSTGRESQL}/create.sql", "queries.sql": f"{POSTGRESQL}/queries.sql"}
LIMIT = re.compile(r"\s+LIMIT\s+\d+(?:\s+OFFSET\s+\d+)?\s*$", re.IGNORECASE)
ORDER = re.compile(r"\bORDER\s+BY\b", re.IGNORECASE)


def duck_command(args):
    return [args.duckdb, "-no-agent", "-batch", "-bail", "-csv", "-noheader", "-init", "/dev/null"]


def duck_rows(args, sql):
    output = command(*duck_command(args), "-c", sql, timeout=args.timeout)
    return list(csv.reader(io.StringIO(output)))


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def stage_source(args, disk, path, url):
    disk.check("before_source_" + path.name)
    if args.source_dir:
        shutil.copyfile(args.source_dir / path.name, path)
    else:
        command("curl", "--fail", "--silent", "--show-error", "--location", "--retry", "2",
                "--max-filesize", "512M", "--max-time", "900", "--speed-limit", "1024",
                "--speed-time", "60", "-o", path, url, timeout=950)
    disk.check("source_" + path.name)


def parquet_fixture(args, ddl, path, shard):
    fields = re.findall(r"^\s+(\w+) ([\w()]+) NOT NULL,?\s*$", ddl, re.MULTILINE)
    if len(fields) != 105:
        raise RuntimeError(f"expected 105 ClickBench source columns, found {len(fields)}")
    source = f"read_parquet({sql_literal(path)}, file_row_number=true)"
    description = {name: kind for name, kind, *_ in duck_rows(args, f"DESCRIBE SELECT * FROM {source}")}
    if set(description) != {name for name, _ in fields} | {"file_row_number"}:
        raise RuntimeError("Parquet column names differ from the ClickBench schema")

    columns = []
    select = []
    text_checks = []
    encoded_text_columns = []
    for name, pg_type in fields:
        pg_type = pg_type.upper()
        ref = '"' + name + '"'
        kind = description[name]
        if kind == "BLOB":
            encoded_text_columns.append(name)
            value = f"decode({ref})"
            text_checks.append(
                f"count(*) FILTER (WHERE {ref} IS NULL OR TRY({value}) IS NULL "
                f"OR contains(TRY({value}), chr(0)))"
            )
        elif pg_type == "DATE" and kind in {"USMALLINT", "INTEGER", "SMALLINT"}:
            value = f"DATE '1970-01-01' + CAST({ref} AS INTEGER)"
        elif pg_type == "TIMESTAMP" and kind == "BIGINT":
            value = f"make_timestamp({ref} * 1000000)"
        elif kind == pg_type:
            value = ref
        else:
            raise RuntimeError(f"unexpected source type for {name}: {kind} to {pg_type}")
        if pg_type == "CHAR":
            if name != "HitColor" or kind != "BLOB":
                raise RuntimeError("unexpected fixed-width source field")
            pg_type = "VARCHAR(1)"
            text_checks.append(f"count(*) FILTER (WHERE length(TRY({value})) <> 1)")
        columns.append(f"{name} {pg_type} NOT NULL")
        select.append(f"{value} AS {ref}")
    projection = ", ".join(select)
    # File row ordinals are stable across readers and each shard has < 10^9 rows.
    columns.append("prism_hit_id bigint PRIMARY KEY")
    select.append(f"{shard} * 1000000000::bigint + file_row_number + 1")
    checks = duck_rows(args, f"SELECT count(*), {', '.join(text_checks)} FROM {source}")[0]
    rows, *bad_text = map(int, checks)
    if not rows or any(bad_text):
        raise RuntimeError(f"source contains {sum(bad_text)} invalid text or HitColor values")
    ranges = duck_rows(args, f"SELECT min(EventDate), max(EventDate), min(EventTime), max(EventTime) FROM {source}")[0]
    return {
        "create_sql": "CREATE TABLE hits(" + ", ".join(columns) + ")",
        "load_select": "SELECT " + ", ".join(select) + f" FROM {source}",
        "projection": projection,
        "parquet_rows": rows,
        "source_columns": len(fields),
        "pg_columns": len(columns),
        "parquet_column_types": description,
        "utf8_decoded_columns": encoded_text_columns,
        "invalid_text_cells": sum(bad_text),
        "event_date_epoch_days": list(map(int, ranges[:2])),
        "event_time_epoch_seconds": list(map(int, ranges[2:])),
    }


def load_hits(admin, args, root, select):
    csv_copy = f"COPY ({select}) TO '/dev/stdout' (FORMAT CSV, HEADER false, NULL '\\N', FORCE_QUOTE *)"
    psql_copy = r"COPY hits FROM STDIN (FORMAT csv, NULL '\N')"
    producer_log = root / "parquet-copy.log"
    pg_log = root / "pg-copy.log"
    started = time.perf_counter_ns()
    with producer_log.open("wb") as duck_errors, pg_log.open("wb") as pg_errors:
        with subprocess.Popen([*duck_command(args), "-c", csv_copy], stdout=subprocess.PIPE,
                              stderr=duck_errors, env=ENV) as producer:
            try:
                pg = subprocess.run([*admin.psql, "-v", "ON_ERROR_STOP=on", "-c", psql_copy],
                                    stdin=producer.stdout, stdout=subprocess.DEVNULL, stderr=pg_errors,
                                    env=ENV, timeout=args.timeout)
            finally:
                producer.stdout.close()
                try:
                    producer.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    producer.terminate()
                    producer.wait(timeout=5)
    if producer.returncode or pg.returncode:
        raise RuntimeError("ClickBench COPY failed\n" + producer_log.read_text()[-2400:] + pg_log.read_text()[-2400:])
    return (time.perf_counter_ns() - started) / 1_000_000


def prepare_clickbench(admin, args, disk, report):
    prepare_server(admin, args, report)
    folder = disk.root / "source"
    folder.mkdir()
    report["benchmark"] = "ClickBench PostgreSQL comparison"
    fixture = report["fixture"] = {
        "upstream_commit": UPSTREAM,
        "source_urls": dict(SQL_URLS),
        "source_shas": {},
        "shards": [],
        "parquet_bytes": 0,
        "parquet_rows": 0,
    }
    for name, url in SQL_URLS.items():
        stage_source(args, disk, folder / name, url)
        fixture["source_shas"][name] = digest(folder / name)
    ddl = (folder / "create.sql").read_text()
    queries = [line.strip().rstrip(";") for line in (folder / "queries.sql").read_text().splitlines() if line.strip()]
    if len(queries) != 43 or any(not q.upper().startswith("SELECT ") for q in queries):
        raise RuntimeError("expected 43 ClickBench SELECT statements")
    report["queries"] = {f"Q{i:02}": {"sql": query, "status": "checking"} for i, query in enumerate(queries)}
    total_copy_ms = 0
    for shard in range(0, 100, 100 // args.shards):
        name = f"hits_{shard}.parquet"
        path = folder / name
        url = f"{PARQUET}/{name}"
        stage_source(args, disk, path, url)
        part = parquet_fixture(args, ddl, path, shard)
        if shard == 0:
            admin.run(part["create_sql"])
            fixture.update({key: part[key] for key in
                            ("create_sql", "source_columns", "pg_columns", "parquet_column_types",
                             "utf8_decoded_columns")})
        elif part["parquet_column_types"] != fixture["parquet_column_types"]:
            raise RuntimeError(f"{name} has a different column schema")
        bytes_on_disk = path.stat().st_size
        fixture["source_urls"][name] = url
        fixture["source_shas"][name] = digest(path)
        copy_ms = load_hits(admin, args, disk.root, part.pop("load_select"))
        path.unlink()
        total_copy_ms += copy_ms
        fixture["parquet_bytes"] += bytes_on_disk
        fixture["parquet_rows"] += part["parquet_rows"]
        fixture["shards"].append({
            "id": shard,
            "parquet_bytes": bytes_on_disk,
            "rows": part["parquet_rows"],
            "copy_ms": copy_ms,
            "event_date_epoch_days": part["event_date_epoch_days"],
            "event_time_epoch_seconds": part["event_time_epoch_seconds"],
        })
        disk.check(f"loaded_{name}")
        print(f"Loaded {len(fixture['shards'])}/{args.shards} shards, {fixture['parquet_rows']:,} rows", flush=True)
    finish_data(admin, args, disk, report, "hits", fixture["parquet_rows"], total_copy_ms)
    print(f"ClickBench source and mirror ready ({report['rows']:,} rows)", flush=True)


def canonical_query(sql, name, width):
    limit = LIMIT.search(sql)
    body = sql[:limit.start()] if limit else sql
    tail = limit.group(0) if limit else ""
    if name in {"Q23", "Q24", "Q25", "Q26"}:
        tie_break = "prism_hit_id"
    elif name in {"Q30", "Q31", "Q32"}:
        # The first two fields identify the group. AVG stays in the projection.
        tie_break = "1, 2"
    else:
        tie_break = ", ".join(map(str, range(1, width + 1)))
    if not tie_break:
        return None
    return body + (", " if ORDER.search(body) else " ORDER BY ") + tie_break + tail


def rows_fingerprint(rows):
    return hashlib.sha256(json.dumps(rows, ensure_ascii=False, separators=(",", ":")).encode()).hexdigest()


def verify_query(pg, prism, fallback, name, result):
    sql = result["sql"]
    try:
        result["pg_plan"] = execution_plan(pg, sql)
        native, _ = pg.run(sql)
    except SQLFailure as error:
        result.update(status="native_error", sqlstate=error.state, error=str(error))
        return
    result.update(pg_rows=len(native), pg_result_sha256=rows_fingerprint(native))
    try:
        result["prism_plan"] = execution_plan(prism, sql)
        if not mirror_plan(result["prism_plan"]["Plan"]):
            result["status"] = "native_fallback"
            return
        result["routed"] = True
        mirrored, _ = prism.run(sql)
    except SQLFailure as error:
        result.update(status="mirror_error", sqlstate=error.state, error=str(error))
        if error.state == "55000" and not result.get("routed"):
            plan = execution_plan(fallback, sql)
            if not mirror_plan(plan["Plan"]):
                result.update(status="native_fallback", fallback_plan=plan)
        return
    result.update(prism_rows=len(mirrored), prism_result_sha256=rows_fingerprint(mirrored))
    ordered = bool(ORDER.search(sql))
    limited = bool(LIMIT.search(sql))
    if ordered and mirrored == native:
        result.update(status="verified", comparison="ordered")
    elif not ordered and not limited and Counter(map(tuple, mirrored)) == Counter(map(tuple, native)):
        result.update(status="verified", comparison="row multiset")
    elif ordered or limited:
        result["status"] = "unresolved_order" if ordered else "unordered_limit"
        width = len((native or mirrored or [()])[0])
        canonical = canonical_query(sql, name, width)
        if canonical:
            try:
                result["deterministic_sql"] = canonical
                result["deterministic_match"] = pg.run(canonical)[0] == prism.run(canonical)[0]
            except SQLFailure as error:
                result["deterministic_error"] = str(error)
    else:
        result["status"] = "result_mismatch"


def measure_result(pg, prism, result):
    clients = {"pg": pg}
    if result["status"] == "verified":
        clients["prism"] = prism
    sql = result["sql"]
    for _ in range(2):
        for client in clients.values():
            client.run(sql)
    samples = []
    for i in range(3):
        order = tuple(clients) if i % 2 == 0 else tuple(reversed(clients))
        samples.append({mode: clients[mode].run(sql)[1] for mode in order})
    medians = {mode: statistics.median(pair[mode] for pair in samples) for mode in clients}
    result.update(samples_ms=samples, median_ms=medians)
    if "prism" in medians:
        result["speedup"] = medians["pg"] / medians["prism"]


def measure_auto_query(clients, name, result):
    sql = result["sql"]
    pg, prism, auto = (clients[mode] for mode in ("pg", "prism", "auto"))
    verify_query(pg, prism, pg, name, result)
    if result["status"] == "native_error":
        return

    auto_plan = execution_plan(auto, sql, analyze=True)
    result["auto_plan"] = auto_plan
    result["auto_route"] = "prism" if mirror_plan(auto_plan["Plan"]) else "pg"
    if result["auto_route"] == "pg":
        # A negligible conversion factor distinguishes a missing candidate
        # from a mirror candidate that lost the normal cost comparison.
        auto.run("SET prism.cost_pg_units_per_ms=0.001")
        try:
            result["auto_candidate_plan"] = execution_plan(auto, sql)
        finally:
            auto.run("RESET prism.cost_pg_units_per_ms")
        result["auto_candidate"] = mirror_plan(result["auto_candidate_plan"]["Plan"])
    else:
        result["auto_candidate"] = True

    usable = {"pg": pg, "auto": auto}
    if result.get("routed") and result["status"] != "mirror_error":
        usable["prism"] = prism
    native = pg.run(sql)[0]
    automatic = auto.run(sql)[0]
    ordered_or_limited = ORDER.search(sql) or LIMIT.search(sql)
    if ordered_or_limited:
        result["auto_match"] = native == automatic
    else:
        result["auto_match"] = Counter(map(tuple, native)) == Counter(map(tuple, automatic))
    if ordered_or_limited and (not result["auto_match"] or result["status"] in
                              ("unresolved_order", "unordered_limit")):
        width = len((native or automatic or [()])[0])
        canonical = result.get("deterministic_sql") or canonical_query(sql, name, width)
        canonical_native = pg.run(canonical)[0]
        result["deterministic_sql"] = canonical
        result["auto_match"] = canonical_native == auto.run(canonical)[0]
        result["auto_comparison"] = "deterministic tie-breaker"
        if "prism" in usable:
            result["deterministic_match"] = canonical_native == prism.run(canonical)[0]
    result["auto_result_sha256"] = rows_fingerprint(automatic)
    for _ in range(2):
        for client in usable.values():
            client.run(sql)
    samples = []
    modes = tuple(usable)
    for index in range(5):
        offset = index % len(modes)
        order = modes[offset:] + modes[:offset]
        samples.append({mode: usable[mode].run(sql)[1] for mode in order})
    median = {mode: statistics.median(pair[mode] for pair in samples) for mode in modes}
    result.update(samples_ms=samples, median_ms=median)
    if "prism" in median and result["auto_match"] and (
        result["status"] == "verified" or result.get("deterministic_match")
    ):
        faster = min(("pg", "prism"), key=median.get)
        chosen = median[result["auto_route"]]
        result["faster_route"] = faster
        result["regret_ms"] = chosen - median[faster]
        result["material_misroute"] = result["regret_ms"] >= max(1.0, 0.15 * median[faster])


def query_auto_routing(psql, root, args, disk, report, warm_sql):
    report["mode"] = "auto-routing"
    report["timing"] = {"warmups_per_mode": 2, "samples_per_mode": 5,
                        "misroute_min_ms": 1.0, "misroute_min_fraction": 0.15}
    with (Session(psql, root / "pg.log") as pg,
          Session(psql, root / "prism.log") as prism,
          Session(psql, root / "auto.log") as auto):
        clients = {"pg": pg, "prism": prism, "auto": auto}
        for client in clients.values():
            client.run("SET duckdb.force_execution=off")
        pg.run(MODES["pg"])
        prism.run(MODES["prism"])
        auto.run("SET prism.enabled=on; SET prism.cost_based_routing=on; SET prism.require_mirror=on")
        auto.run(warm_sql)
        auto.run("RESET prism.require_mirror")
        for name, result in report["queries"].items():
            try:
                measure_auto_query(clients, name, result)
            except SQLFailure as error:
                result["measurement_error"] = str(error)
            disk.check("measured_" + name)
            times = {mode: round(ms, 2) for mode, ms in result.get("median_ms", {}).items()}
            print(f"{name}: {result.get('auto_route', '?')} {result['status']} {times}", flush=True)
    comparable = [r for r in report["queries"].values() if "faster_route" in r]
    report["auto_summary"] = {
        "comparable": len(comparable),
        "mirror_choices": sum(r["auto_route"] == "prism" for r in comparable),
        "misroutes": sum(r["faster_route"] != r["auto_route"] for r in comparable),
        "material_misroutes": sum(r["material_misroute"] for r in comparable),
        "material_candidate_misroutes": sum(r["auto_candidate"] and r["material_misroute"] for r in comparable),
        "total_regret_ms": sum(r["regret_ms"] for r in comparable),
    }
    failed = [name for name, r in report["queries"].items()
              if not r.get("auto_match") or "measurement_error" in r or
              r.get("deterministic_match") is False]
    if failed:
        raise RuntimeError("automatic route verification failed for " + ", ".join(failed))


def query_clickbench(psql, root, args, disk, report):
    if args.auto_route:
        query_auto_routing(psql, root, args, disk, report, "SELECT count(*) FROM hits")
        return
    with Session(psql, root / "pg.log") as pg, Session(psql, root / "prism.log") as prism, \
            Session(psql, root / "fallback.log") as fallback:
        for client in (pg, prism, fallback):
            client.run("SET duckdb.force_execution=off")
        pg.run(MODES["pg"])
        prism.run(MODES["prism"])
        fallback.run("SET prism.enabled=on; SET prism.require_mirror=off")
        for name, query in report["queries"].items():
            verify_query(pg, prism, fallback, name, query)
            print(f"{name}: {query['status']}", flush=True)
            disk.check("verified_" + name)
        if args.measure:
            for name, query in report["queries"].items():
                if query["status"] != "native_error":
                    try:
                        measure_result(pg, prism, query)
                    except SQLFailure as error:
                        query["measurement_error"] = str(error)
                    disk.check("measured_" + name)
                    print(f"{name}: measured {query.get('median_ms', {})}", flush=True)
    counts = Counter(query["status"] for query in report["queries"].values())
    report["coverage"] = dict(counts)
    report["mirror_plan_count"] = sum(bool(q.get("routed")) for q in report["queries"].values())
    print("ClickBench coverage " + ", ".join(f"{key}={value}" for key, value in counts.items()), flush=True)


if __name__ == "__main__":
    def path(value):
        return Path(value).resolve()

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", required=True, type=path)
    parser.add_argument("--duckdb", required=True, type=path)
    parser.add_argument("--report", required=True, type=path)
    parser.add_argument("--build-manifest", type=path)
    parser.add_argument("--source-dir", type=path, help="directory with the pinned SQL files and selected shards")
    parser.add_argument("--shards", type=int, choices=(1, 5, 10, 50, 100), default=1,
                        help="number of evenly spaced Parquet shards")
    parser.add_argument("--scratch", type=path, default=Path("/tmp").resolve())
    parser.add_argument("--max-gib", type=float, default=32)
    parser.add_argument("--min-free-gib", type=float, default=64)
    parser.add_argument("--timeout", type=int, default=1800)
    parser.add_argument("--measure", action="store_true")
    parser.add_argument("--auto-route", action="store_true", help="time native PG, forced mirrors, and automatic routing")
    parser.set_defaults(rows=None, duckdb_threads=None)
    args = parser.parse_args()
    if not args.scratch.is_dir() or args.timeout < 1:
        parser.error("use an existing scratch directory and a positive timeout")
    if (not math.isfinite(args.max_gib) or args.max_gib <= 0
            or not math.isfinite(args.min_free_gib) or args.min_free_gib < 0):
        parser.error("use finite disk limits with a positive tier budget and nonnegative free-space limit")
    signal.signal(signal.SIGINT, terminate)
    signal.signal(signal.SIGTERM, terminate)
    main(args, prepare=prepare_clickbench, query=query_clickbench)
