#!/usr/bin/env python3
"""Compare PG Heap, pg_duckdb Heap scans, and shared DuckDB mirror queries."""

import argparse
from pathlib import Path
import re
import tempfile

from recovery import Node
from smoke import run, wait_for


MIRROR = "Execution: Shared DuckDB via pg_duckdb and Quack"
HEAP = "Execution: PostgreSQL Heap"
EXPLAIN = "EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, TIMING OFF) "


def route_test(node):
    def assert_remote(plan, *sql_parts):
        assert "Custom Scan (PrismMirrorScan)" in plan and MIRROR in plan, plan
        assert "(never executed)" in plan, plan
        sql = next(line for line in plan.splitlines() if "Mirror SQL:" in line)
        assert all(part in sql for part in sql_parts), (sql, sql_parts)
        assert "token=" not in plan and "/*prism:" not in plan, plan

    def compare(label, query, pushdown=()):
        native = node.pg(query + ";")
        upstream = node.pg("SET duckdb.force_execution=on; " + query + ";")
        assert native == upstream, (label, native, upstream)
        assert "DuckDBScan" in node.pg("SET duckdb.force_execution=on; " + EXPLAIN + query + ";"), label
        prism = node.pg("SET prism.enabled=on; " + query + ";")
        assert prism == native, (label, prism, native)
        explain = node.pg("SET prism.enabled=on; " + EXPLAIN + query + ";")
        if pushdown:
            assert_remote(explain, *pushdown)
        else:
            assert MIRROR not in explain, (label, explain)
        print(f"{label}: {'mirror' if pushdown else 'PG fallback'}", flush=True)

    def describe(options, query):
        return node.pg(f"{options};\n{query}\n\\gdesc\n")

    def reject(sql, message):
        args = [node.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *node.connection, "-d", "postgres"]
        result = run(args, sql, check=False)
        assert result.returncode and message in result.stderr, result.stderr

    def division_error(query, mode):
        args = [node.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *node.connection, "-d", "postgres"]
        result = run(args, "\\set VERBOSITY verbose\n" + mode + query + ";", check=False)
        error = re.search(r"^ERROR:\s+(\w{5}): (.+)$", result.stderr, re.MULTILINE)
        assert result.returncode and error, (query, mode, result.stderr)
        return error.groups()

    try:
        node.initialize()
        node.start()
        node.pg("CREATE ROLE prism_analytics; CREATE ROLE analyst; GRANT prism_analytics TO analyst;")
        node.stop()
        with (node.data / "postgresql.conf").open("a") as config:
            config.write("duckdb.postgres_role = 'prism_analytics'\n"
                         "prism.flush_at_wal_end = off\nprism.flush_ms = 2500\n")
        node.start()
        node.pg("CREATE EXTENSION pg_prism CASCADE;")
        if node.extensions:
            node.pg("SELECT duckdb.install_extension('httpfs', 'https://extensions.duckdb.org');"
                    "SELECT duckdb.install_extension('quack', 'https://extensions.duckdb.org');")
        node.pg("""
            CREATE TABLE sales(id bigint PRIMARY KEY, customer integer, amount bigint, memo varchar(80), active bool);
            CREATE TABLE customers(id integer PRIMARY KEY, region integer);
            CREATE TABLE divisions(id integer PRIMARY KEY, a2 smallint, a4 integer, a8 bigint,
                                   b2 smallint, b4 integer, b8 bigint);
            CREATE TABLE heap_only(id integer PRIMARY KEY, flag integer);
            CREATE SCHEMA branch;
            CREATE TABLE branch.sales(id bigint PRIMARY KEY, amount bigint);
            CREATE FUNCTION plus_ten(bigint) RETURNS bigint LANGUAGE sql IMMUTABLE
            AS $$ SELECT $1 + 10 $$;
            INSERT INTO sales VALUES (1,1,20,'first',true),(2,1,15,'O''Reilly',true),
                 (3,2,NULL,'none',NULL),(4,3,7,'last',false),(5,NULL,9,'orphan',false);
            INSERT INTO customers VALUES (1,10),(2,20),(3,10),(4,30);
            INSERT INTO heap_only VALUES (1,1),(2,2);
            INSERT INTO branch.sales VALUES (1,100),(4,200);
            INSERT INTO divisions VALUES
                (1,5,5,5,2,2,2), (2,-5,-5,-5,2,2,2),
                (3,5,5,5,-2,-2,-2), (4,-5,-5,-5,-2,-2,-2),
                (5,NULL,NULL,NULL,0,0,0), (6,5,5,5,NULL,NULL,NULL),
                (7,32767,2147483647,9223372036854775807,1,1,1),
                (8,-32768,-2147483648,-9223372036854775808,-1,-1,-1),
                (9,5,5,5,0,0,0);
            BEGIN;
            SELECT prism.create_mirror('sales');
            SELECT prism.create_mirror('customers');
            SELECT prism.create_mirror('branch.sales');
            SELECT prism.create_mirror('divisions');
            COMMIT;
            GRANT SELECT (id,customer) ON sales TO analyst;
        """)
        wait_for(lambda: node.pg("SELECT count(*) FROM prism.status WHERE state='ready'"), "4")
        assert "PrismMirrorScan" not in node.pg(EXPLAIN + "SELECT count(*) FROM sales;")

        compare("projection, filter, order, offset and limit",
                "SELECT id,memo FROM sales WHERE id >= 1 ORDER BY id DESC LIMIT 2 OFFSET 1",
                ("WHERE", "ORDER BY", "LIMIT 2", "OFFSET 1"))
        compare("text equality and NULL predicates",
                "SELECT id,memo FROM sales WHERE memo='O''Reilly' OR active IS NULL ORDER BY id",
                ("'O''Reilly'", "IS NULL"))
        compare("aggregate, group, having and null ordering",
                "SELECT customer,count(*) AS n,sum(amount) AS total,min(id),max(id) FROM sales "
                "GROUP BY customer HAVING count(*) >= 1 ORDER BY customer NULLS FIRST",
                ("GROUP BY", "HAVING", "NULLS FIRST"))
        compare("distinct aggregate", "SELECT count(DISTINCT customer) FROM sales", ("count(DISTINCT",))
        compare("widened integer sum", "SELECT sum(customer) FROM sales", ("sum(customer)",))
        compare("inner join and aggregate",
                "SELECT c.region,count(*),sum(s.amount) FROM sales s JOIN customers c ON s.customer=c.id "
                "WHERE s.id > 1 GROUP BY c.region ORDER BY c.region",
                ("JOIN", "GROUP BY", "WHERE"))
        compare("left join", "SELECT s.id,c.region FROM sales s LEFT JOIN customers c ON s.customer=c.id ORDER BY s.id",
                ("LEFT JOIN",))
        compare("join with an unmirrored relation",
                "SELECT s.id,h.flag FROM sales s JOIN heap_only h ON s.customer=h.id ORDER BY s.id")
        compare("CTE", "WITH grouped AS (SELECT customer,count(*) AS n FROM sales GROUP BY customer) "
                "SELECT customer,n FROM grouped ORDER BY customer NULLS FIRST", ("WITH", "GROUP BY"))
        compare("window", "SELECT id,row_number() OVER (PARTITION BY customer ORDER BY id) FROM sales ORDER BY id",
                ("OVER", "PARTITION BY"))
        compare("subquery", "SELECT s.id FROM (SELECT id,customer FROM sales WHERE amount > 5) s "
                "ORDER BY s.customer DESC,s.id LIMIT 2", ("WHERE", "ORDER BY", "LIMIT 2"))
        compare("integer arithmetic", "SELECT id, (amount + 1) * 2 - id FROM sales ORDER BY id", ("+", "*", "-"))
        compare("ordinary operators bound by DuckDB",
                "SELECT id,-amount,amount % 3,active > false FROM sales ORDER BY id", ("-", "%", ">"))
        compare("functions bound by DuckDB",
                "SELECT id,length(memo),reverse(memo),abs(amount),md5(memo) FROM sales ORDER BY id",
                ("length", "reverse", "abs", "md5"))
        compare("ordinary window function bound by DuckDB",
                "SELECT id,lag(amount) OVER (PARTITION BY customer ORDER BY id) FROM sales ORDER BY id",
                ("lag", "OVER"))
        compare("ordinary aggregate bound by DuckDB", "SELECT bit_and(amount) FROM sales", ("bit_and",))
        compare("ordering inside an aggregate",
                "SELECT string_agg(memo, ',' ORDER BY id DESC) FROM sales", ("string_agg", "ORDER BY"))
        compare("nested unmirrored relation", "WITH t AS (SELECT id FROM heap_only) "
                "SELECT count(*) FROM sales s JOIN t ON s.customer=t.id")

        public_oid, branch_oid = node.pg("SELECT 'public.sales'::regclass::oid,'branch.sales'::regclass::oid;").split("|")
        compare("OID mapping with duplicate names", "WITH sales AS MATERIALIZED "
                "(SELECT id,amount FROM branch.sales) SELECT s.id,s.amount-o.amount FROM sales s "
                "JOIN public.sales o ON s.id=o.id ORDER BY s.id",
                (f"prism_mirror.r_{public_oid}", f"prism_mirror.r_{branch_oid}", "MATERIALIZED"))

        native = "SET prism.enabled=off; "
        strict = "SET prism.require_mirror=on; "
        widths = {2: "smallint", 4: "integer", 8: "bigint"}
        pairs = [(left, right) for left in widths for right in widths]
        quotients = ", ".join(f"a{left} / b{right} AS div_{left}_{right}" for left, right in pairs)
        division = f"SELECT id, {quotients} FROM divisions WHERE id < 8 ORDER BY id"
        assert node.pg(strict + division) == node.pg(native + division)
        types = ["id|integer", *(f"div_{left}_{right}|{widths[max(left, right)]}" for left, right in pairs)]
        assert describe(strict, division).splitlines() == describe(native, division).splitlines() == types
        assert_remote(node.pg(strict + EXPLAIN + division), "//")

        widened = "SELECT a2 / b4, a2 / b8, a4 / b8 FROM divisions WHERE id=8"
        assert node.pg(strict + widened) == node.pg(native + widened) == "32768|32768|2147483648"
        predicate = "SELECT id FROM sales WHERE amount / 2 = 7 ORDER BY id"
        assert node.pg(strict + predicate) == node.pg(native + predicate) == "2"
        assert_remote(node.pg(strict + EXPLAIN + predicate), "//", "WHERE")
        prepared = ("SET plan_cache_mode=force_generic_plan; PREPARE quotient(smallint) AS "
                    "SELECT amount / $1 FROM sales WHERE id=2; EXECUTE quotient(-2);")
        assert node.pg(strict + prepared) == node.pg(native + prepared) == "-7"

        for left, right in pairs:
            zero = f"SELECT a{left} / b{right} FROM divisions WHERE id=9"
            assert division_error(zero, strict) == division_error(zero, native) == ("22012", "division by zero"), zero
            if left >= right:
                overflow = f"SELECT a{left} / b{right} FROM divisions WHERE id=8"
                expected = ("22003", f"{widths[left]} out of range")
                assert division_error(overflow, strict) == division_error(overflow, native) == expected, overflow
        zero = "SELECT a8 / b8 FROM divisions WHERE id=9"
        overflow = "SELECT a8 / b8 FROM divisions WHERE id=8"
        assert division_error(EXPLAIN + zero, strict) == ("22012", "division by zero")
        assert division_error(EXPLAIN + overflow, strict) == ("22003", "bigint out of range")
        assert division_error(zero, "SET prism.enabled=on; ") == ("22012", "division by zero")
        print("PASS: integer division pushdown, all nine type pairs, zero, and overflow", flush=True)

        custom_function = "SELECT plus_ten(id) FROM sales ORDER BY id"
        assert node.pg("SET prism.enabled=on; " + custom_function) == node.pg(custom_function)
        assert MIRROR not in node.pg("SET prism.enabled=on; " + EXPLAIN + custom_function)
        unbound = "SELECT id,quote_ident(memo) FROM sales ORDER BY id"
        assert node.pg("SET prism.enabled=on; " + unbound) == node.pg(unbound)
        unbound_plan = node.pg("SET prism.enabled=on; " + EXPLAIN + unbound)
        assert HEAP in unbound_plan and "could not start" in unbound_plan, unbound_plan
        reject("\\set VERBOSITY verbose\nSET prism.require_mirror=on; " + unbound + ";", "55000")
        regex_alternatives = "SELECT regexp_replace(memo, '(O|O'')', 'X') FROM sales WHERE id=2"
        assert node.pg("SET prism.enabled=on; " + regex_alternatives) == node.pg(regex_alternatives) == "XReilly"
        assert MIRROR not in node.pg("SET prism.enabled=on; " + EXPLAIN + regex_alternatives)
        case_sensitive_names = ('WITH "S" AS (SELECT id FROM sales), s AS (SELECT id FROM branch.sales) '
                                'SELECT a.id,b.id FROM "S" a JOIN s b ON a.id=b.id ORDER BY a.id')
        assert node.pg("SET prism.enabled=on; " + case_sensitive_names) == "1|1\n4|4"
        assert MIRROR not in node.pg("SET prism.enabled=on; " + EXPLAIN + case_sensitive_names)
        modifying_cte = ("WITH changed AS (UPDATE sales SET amount=0 WHERE id=-999 RETURNING id) "
                         "SELECT count(*) FROM changed")
        assert "PrismMirrorScan" not in node.pg("SET prism.enabled=on; " + EXPLAIN + modifying_cte)

        query = "SELECT id AS identifier,memo,active FROM sales ORDER BY id"
        assert describe("SET prism.enabled=on", query) == describe("SET prism.enabled=off", query)
        query = "SELECT count(*) AS n,sum(amount) AS total FROM sales"
        assert describe("SET prism.enabled=on", query) == describe("SET prism.enabled=off", query) == "n|bigint\ntotal|numeric"

        cached = node.pg("SET plan_cache_mode=force_generic_plan; "
                         "PREPARE report AS SELECT count(*) FROM sales; " + EXPLAIN + "EXECUTE report; "
                         "SET prism.enabled=on; " + EXPLAIN + "EXECUTE report; "
                         "SET prism.enabled=off; " + EXPLAIN + "EXECUTE report;")
        assert len(re.findall(r"Execution: Shared DuckDB", cached)) == 1, cached
        assert len(re.findall(r"Custom Scan \(PrismMirrorScan\)", cached)) == 1, cached
        assert "6" == node.pg("SET prism.enabled=on; BEGIN; INSERT INTO sales(id) VALUES (10); "
                              "SELECT count(*) FROM sales; ROLLBACK;")
        assert MIRROR not in node.pg("SET prism.enabled=on; BEGIN; " + EXPLAIN + "SELECT count(*) FROM sales; ROLLBACK;")

        assert_remote(node.pg("SET ROLE analyst; SET prism.enabled=on; " + EXPLAIN +
                              "SELECT id,customer FROM sales ORDER BY id;"), "ORDER BY")
        assert_remote(node.pg("SET ROLE analyst; SET prism.enabled=on; " + EXPLAIN +
                              "WITH t AS (SELECT id,customer FROM sales) SELECT id FROM t ORDER BY customer,id;"),
                      "WITH", "ORDER BY")
        reject("SET ROLE analyst; SET prism.enabled=on; SELECT id,amount FROM sales;", "permission denied")
        reject("SET ROLE analyst; SET prism.enabled=on; WITH t AS (SELECT id,amount FROM sales) "
               "SELECT count(*) FROM t;", "permission denied")
        node.pg("ALTER TABLE sales ENABLE ROW LEVEL SECURITY; "
                "CREATE POLICY only_first ON sales TO analyst USING (id=1);")
        assert node.pg("SET ROLE analyst; SET prism.enabled=on; SELECT id,customer FROM sales ORDER BY id;") == "1|1"
        assert MIRROR not in node.pg("SET ROLE analyst; SET prism.enabled=on; " + EXPLAIN + "SELECT id FROM sales;")
        node.pg("ALTER TABLE sales DISABLE ROW LEVEL SECURITY;")
        wait_for(lambda: node.pg("SELECT state FROM prism.status WHERE source='sales'::regclass"), "ready")

        reader = node.pg("SELECT prism.reader_sql('sales'::regclass);")
        prefix, suffix = reader.split("', '", 1)
        for query in ("SELECT 42", "EXPLAIN (ANALYZE, FORMAT JSON) SELECT 42"):
            forged = prefix + "', '/*prism:" + "0" * 64 + "*/ " + query + "', token=" + suffix.split("token=", 1)[1]
            reject("SELECT duckdb.load_extension('quack');\nSELECT * FROM duckdb.query($sql$" + forged + "$sql$);",
                   "Authorization failed")

        after = node.pg("INSERT INTO sales(id) VALUES (100); SELECT pg_current_wal_flush_lsn();")
        deferred = node.pg("""
            SET prism.enabled=on;
            SELECT count(*) FROM sales;
            SET prism.max_lag_bytes=0;
            SELECT count(*) FROM sales;
        """)
        assert deferred == "5\n6", deferred
        assert HEAP in node.pg("SET prism.enabled=on; SET prism.max_lag_bytes=0; " + EXPLAIN +
                               "SELECT count(*) FROM sales;"), "freshness fallback"
        wait_for(lambda: node.pg(f"SELECT bool_and(applied_lsn >= '{after}') FROM prism.status;"), "t")
        assert node.pg("SET prism.enabled=on; SELECT count(*) FROM sales;") == "6"

        removed = node.pg("SET plan_cache_mode=force_generic_plan; SET prism.enabled=on; "
                          "PREPARE report AS WITH t AS MATERIALIZED (SELECT id, customer FROM sales) "
                          "SELECT id FROM t ORDER BY customer, id; " + EXPLAIN + "EXECUTE report; "
                          "SELECT prism.drop_mirror('sales'::regclass::oid); "
                          "DO $$ BEGIN FOR i IN 1..100 LOOP "
                          "IF (SELECT state FROM prism.table_status('sales'::regclass::oid)) = 'invalid' THEN RETURN; END IF; "
                          "PERFORM pg_sleep(0.02); END LOOP; RAISE EXCEPTION 'mirror still registered'; END $$; "
                          + EXPLAIN + "EXECUTE report;")
        assert MIRROR in removed and HEAP in removed, removed
        assert removed.count("Custom Scan (PrismMirrorScan)") == 2, removed
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-28:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    parser.add_argument("--duckdb-extension-dir", type=Path, help="override the installed Prism bundle")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-routing-", dir="/tmp") as directory:
        route_test(Node(args.pg_bin.resolve(), args.duckdb_extension_dir and args.duckdb_extension_dir.resolve(),
                        Path(directory).resolve()))
    print("PASS: routing, pg_duckdb comparison, types, plan cache, ACLs, authorization and freshness")
