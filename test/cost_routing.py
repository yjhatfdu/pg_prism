#!/usr/bin/env python3
"""Exercise native and mirror path selection in PostgreSQL's optimizer."""

import argparse
import json
from pathlib import Path
import tempfile

from recovery import Node
from smoke import wait_for


MODE = "SET prism.enabled=on; SET prism.cost_based_routing=on;"
EXPLAIN = "EXPLAIN (FORMAT JSON) "
SUM = "SELECT sum(amount) FROM events"
POINT = "SELECT amount FROM events WHERE id=100"
RANGE = "SELECT sum(amount) FROM events WHERE id BETWEEN $1 AND $2"


def plans(output):
    """Decode consecutive JSON results emitted by the same psql backend."""
    decoder = json.JSONDecoder()
    output = output.strip()
    while output:
        value, offset = decoder.raw_decode(output)
        yield value[0]["Plan"]
        output = output[offset:].lstrip()


def is_mirror(plan):
    return plan.get("Custom Plan Provider") == "PrismMirrorScan"


def cost_routing_test(node):
    node.initialize()
    try:
        node.start()
        dimensions = ", ".join(f"measure_{i} integer" for i in range(32))
        values = ", ".join(f"(i % {i + 11})::integer" for i in range(32))
        node.pg(f"""
            CREATE EXTENSION pg_prism CASCADE;
            CREATE TABLE events(id bigint PRIMARY KEY, bucket integer, amount integer, {dimensions});
            CREATE TABLE buckets(id integer PRIMARY KEY, label text);
            INSERT INTO events SELECT i, i % 256, i % 1000, {values}
                FROM generate_series(1, 1000000) AS g(i);
            INSERT INTO buckets SELECT i, 'group-' || i FROM generate_series(0, 255) AS g(i);
            ANALYZE events;
            ANALYZE buckets;
            SELECT prism.create_mirror('events');
            SELECT prism.create_mirror('buckets');
        """)
        wait_for(lambda: node.pg("SELECT count(*) FROM prism.status WHERE state='ready';"), "2", timeout=120)

        assert node.pg("SHOW prism.cost_based_routing;") == "off"
        default_route, = plans(node.pg(f"SET prism.enabled=on; {EXPLAIN}{POINT};"))
        assert is_mirror(default_route), default_route

        cold, = plans(node.pg(f"{MODE} {EXPLAIN}{SUM};"))
        assert not is_mirror(cold), cold

        # A heavier query can justify the first mirror access in a cold
        # backend. That access should reconsider cached native decisions.
        many_sums = ", ".join(f"sum(measure_{i}) AS s{i}" for i in range(32))
        before, after = plans(node.pg(f"""
            {MODE}
            SET prism.cost_cold_startup_ms={cold['Total Cost'] / 1000};
            SET plan_cache_mode=force_generic_plan;
            PREPARE totals AS {SUM};
            {EXPLAIN} EXECUTE totals;
            SELECT {many_sums} FROM events \\gset
            {EXPLAIN} EXECUTE totals;
        """))
        assert not is_mirror(before) and is_mirror(after), (before, after)

        two_columns = "SELECT sum(amount), sum(measure_0) FROM events"
        join = """
            SELECT sum(e.amount) FROM events e JOIN buckets b ON b.id = e.bucket
            WHERE b.label LIKE 'group-1%'
        """
        # Run a real mirror query in this backend before costing warm queries.
        warm = (
            MODE + " SET prism.require_mirror=on;\n"
            "SELECT count(*) FROM events \\gset\n"
            "RESET prism.require_mirror;\n"
        )
        point, narrow, wide, joined = plans(node.pg(
            warm + f"{EXPLAIN}{POINT}; {EXPLAIN}{SUM}; {EXPLAIN}{two_columns}; {EXPLAIN}{join};"
        ))
        assert point["Node Type"] in ("Index Scan", "Index Only Scan"), point
        assert is_mirror(narrow) and is_mirror(wide) and is_mirror(joined), (narrow, wide, joined)
        narrow_bytes = narrow["Estimated projected bytes"]
        wide_bytes = wide["Estimated projected bytes"]
        assert 3_800_000 <= narrow_bytes <= 4_200_000, narrow
        assert abs(wide_bytes - 2 * narrow_bytes) <= 1, wide
        assert narrow["Total Cost"] < wide["Total Cost"], (narrow, wide)
        assert narrow["Total Cost"] < narrow["Native total cost"], narrow

        narrow_range, wide_range = plans(node.pg(warm + f"""
            SET plan_cache_mode=force_custom_plan;
            PREPARE report(bigint,bigint) AS {RANGE};
            {EXPLAIN} EXECUTE report(1,100);
            {EXPLAIN} EXECUTE report(1,1000000);
        """))
        assert not is_mirror(narrow_range) and is_mirror(wide_range), (narrow_range, wide_range)
        bound_results = node.pg(warm + f"""
            SET plan_cache_mode=force_custom_plan;
            PREPARE report(bigint,bigint) AS {RANGE};
            EXECUTE report(1,100);
            EXECUTE report(1,1000000);
        """)
        assert bound_results == "5050\n499500000", bound_results
        assert node.pg(warm + join) == node.pg(join)

        ordered = "SELECT amount FROM events ORDER BY bucket, id LIMIT 100"
        semi_join = """
            SELECT sum(e.amount) FROM events e WHERE EXISTS
                (SELECT 1 FROM buckets b WHERE b.id = e.bucket AND b.label LIKE 'group-1%')
        """
        for query in (ordered, semi_join):
            plan, = plans(node.pg(warm + EXPLAIN + query))
            assert is_mirror(plan), plan
            assert node.pg(warm + query) == node.pg(query)
        assert node.pg(warm + "SET prism.min_lsn='FFFFFFFF/FFFFFFFF';" + ordered) == node.pg(ordered)

        nested = """
            SET plan_cache_mode=force_generic_plan;
            PREPARE large_buckets(bigint) AS
                SELECT e.bucket, sum(e.amount) AS total
                FROM events e JOIN buckets b ON b.id = e.bucket
                WHERE e.bucket IN (
                    SELECT bucket FROM events GROUP BY bucket HAVING sum(amount) > $1)
                GROUP BY e.bucket ORDER BY total DESC, e.bucket LIMIT 10;
        """
        whole_query, = plans(node.pg(warm + nested + EXPLAIN + "EXECUTE large_buckets(1500000);"))
        assert is_mirror(whole_query) and whole_query["Cost estimate"] == "Whole query", whole_query
        projected = whole_query["Estimated projected bytes"]
        assert 15_200_000 <= projected <= 16_800_000, whole_query
        executions = "EXECUTE large_buckets(1500000); EXECUTE large_buckets(2100000);"
        native_results = node.pg(nested + executions)
        assert native_results and node.pg(warm + nested + executions) == native_results
        native_fallback = node.pg(warm + nested + "EXECUTE large_buckets(2100000);"
                                   "SET prism.min_lsn='FFFFFFFF/FFFFFFFF';" + executions)
        assert native_fallback == native_results, native_fallback

        initplan = """
            SET plan_cache_mode=force_generic_plan;
            SET prism.cost_warm_startup_ms=10;
            SET prism.cost_pg_index_heap_tuple_us=0;
            PREPARE repeated_probes AS
                SELECT sum(e.measure_0)
                FROM buckets b JOIN events e ON e.id = b.id * 3000 + 100
                HAVING sum(e.measure_0) > (
                    SELECT sum(i.measure_0) FROM buckets b2
                    JOIN events i ON i.id = b2.id * 3000 + 100 WHERE b2.id < 100);
        """
        before_floor, after_floor = plans(node.pg(warm + initplan + f"""
            {EXPLAIN} EXECUTE repeated_probes;
            SET prism.cost_pg_index_heap_tuple_us=100;
            {EXPLAIN} EXECUTE repeated_probes;
        """))
        assert not is_mirror(before_floor) and is_mirror(after_floor), (before_floor, after_floor)
        assert after_floor["Estimated repeated heap tuples"] >= 200, after_floor
        assert after_floor["Native comparison cost"] > after_floor["Native total cost"], after_floor
        assert node.pg(warm + initplan + "SET prism.cost_pg_index_heap_tuple_us=100;"
                       "EXECUTE repeated_probes;") == node.pg(initplan + "EXECUTE repeated_probes;")

        # Reuse one cached plan for multiple executions and change only the
        # freshness floor. The remote path must use its original PG child.
        cached, fallback = plans(node.pg(warm + f"""
            SET plan_cache_mode=force_generic_plan;
            PREPARE totals AS {SUM};
            {EXPLAIN} EXECUTE totals;
            SET prism.min_lsn='FFFFFFFF/FFFFFFFF';
            EXPLAIN (ANALYZE, FORMAT JSON) EXECUTE totals;
        """))
        assert is_mirror(cached) and is_mirror(fallback), (cached, fallback)
        assert fallback["Execution"] == "PostgreSQL Heap", fallback
        assert "prism.min_lsn" in fallback["Mirror fallback"], fallback
        assert fallback["Plans"][0]["Actual Loops"] == 1, fallback

        cached_native, cached_mirror = plans(node.pg(warm + f"""
            SET plan_cache_mode=force_generic_plan;
            PREPARE point AS {POINT};
            {EXPLAIN} EXECUTE point;
            SET prism.require_mirror=on;
            {EXPLAIN} EXECUTE point;
        """))
        assert not is_mirror(cached_native) and is_mirror(cached_mirror), (cached_native, cached_mirror)
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-24:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-cost-routing-", dir="/tmp") as directory:
        cost_routing_test(Node(args.pg_bin.resolve(), None, Path(directory).resolve()))
    print("PASS: cost routing, parameter ranges, InitPlan index probes, cached fallback, and strict mode")
