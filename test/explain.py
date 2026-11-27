#!/usr/bin/env python3
"""Check physical and profiled DuckDB plans in PostgreSQL EXPLAIN."""

import argparse
import json
from pathlib import Path
import re
import tempfile

from recovery import Node
from smoke import free_port, wait_for


def explain_test(node):
    enable = "SET prism.require_mirror=on; "
    query = ("SELECT c.id, sum(o.amount) FROM orders o JOIN customers c ON o.customer=c.id "
             "WHERE o.amount > 12 GROUP BY c.id ORDER BY c.id;")

    def explain(statement, options, setting=enable):
        return json.loads(node.pg(setting + f"EXPLAIN (FORMAT JSON, {options}) " + statement))[0]["Plan"]

    def operators(plan):
        for operator in plan["Plans"]:
            yield operator
            if "Plans" in operator:
                yield from operators(operator)

    try:
        node.initialize()
        node.start()
        node.pg("""
            CREATE EXTENSION pg_prism CASCADE;
            CREATE TABLE orders(id bigint PRIMARY KEY, customer integer, amount bigint);
            CREATE TABLE customers(id integer PRIMARY KEY);
            CREATE TABLE raw_log(id bigint PRIMARY KEY);
            INSERT INTO orders SELECT i, 1 + i % 20, i FROM generate_series(1,120) AS s(i);
            INSERT INTO customers SELECT i FROM generate_series(1,20) AS s(i);
            SELECT prism.create_mirror('orders'), prism.create_mirror('customers');
        """)
        wait_for(lambda: node.pg("SELECT count(*) FROM prism.status WHERE state='ready';"), "2")

        text = node.pg(enable + "EXPLAIN (VERBOSE, COSTS OFF) " + query)
        assert "Custom Scan (PrismMirrorScan)" in text and "\n  DuckDB Plan:\n" in text, text
        arrows = re.findall(r"^( +)->  [A-Z_]+", text.split("DuckDB Plan:\n")[1], re.MULTILINE)
        assert len(arrows) >= 3 and len(arrows[0]) < max(map(len, arrows)), text
        assert "SEQ_SCAN" in text and "Filters:" in text, text

        estimate = explain(query, "COSTS ON")
        assert estimate["Custom Plan Provider"] == "PrismMirrorScan"
        physical = estimate["DuckDB Plan"]
        assert physical["Profiled"] is False
        nodes = list(operators(physical))
        assert any(node["Node Type"].endswith("JOIN") and len(node["Plans"]) == 2 for node in nodes)
        assert any(isinstance(node.get("Plan Rows"), int) for node in nodes)
        assert all("Actual Rows" not in node for node in nodes)

        executed = explain(query, "ANALYZE")
        profile = executed["DuckDB Plan"]
        assert profile["Profiled"] is True and executed["Actual Rows"] == 20
        assert isinstance(profile["DuckDB Execution Time"], (float, int))
        assert profile["Plans"][0]["Actual Rows"] == 20
        assert any("Operator Time" in node for node in operators(profile))

        cte = ("WITH t AS MATERIALIZED (SELECT id FROM orders WHERE id < 5) "
               "SELECT id FROM t WHERE id > 1 ORDER BY id;")
        executed = explain(cte, "ANALYZE, TIMING OFF")
        assert executed["DuckDB Plan"]["Profiled"] is True and executed["Actual Rows"] == 3
        assert all("Operator Time" not in node for node in operators(executed["DuckDB Plan"]))

        fast_count = explain("SELECT count(*) FROM orders;", "ANALYZE")
        assert fast_count["Actual Rows"] == 1
        assert fast_count["DuckDB Plan"]["Plans"][0]["Node Type"] == "COLUMN_DATA_SCAN"
        assert fast_count["DuckDB Plan"]["Profiled"] is False
        assert "materialized" in fast_count["DuckDB Profile"]

        bound = node.pg(enable + "SET plan_cache_mode=force_generic_plan; "
                        "PREPARE report(bigint) AS SELECT id FROM orders WHERE id > $1; "
                        "EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) EXECUTE report(116);")
        bound_plan = json.loads(bound)[0]["Plan"]
        assert bound_plan["DuckDB Plan"]["Profiled"] is True and bound_plan["Actual Rows"] == 4
        assert "Mirror SQL" not in bound_plan

        serialized = explain(query, "ANALYZE, SERIALIZE TEXT")
        assert serialized["Actual Rows"] == 20 and serialized["DuckDB Plan"]["Profiled"] is False
        native = explain("SELECT * FROM raw_log;", "ANALYZE", "SET prism.enabled=on; ")
        assert "DuckDB Plan" not in native and native["Node Type"] == "Seq Scan"
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-30:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-explain-", dir="/tmp") as directory:
        explain_test(Node(args.pg_bin.resolve(), None, Path(directory).resolve(), free_port()))
    print("PASS: text and structured DuckDB plans, single-pass profiling, optimized count, prepared plans, and fallback")
