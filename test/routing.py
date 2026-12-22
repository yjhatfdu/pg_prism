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
        if sql_parts:
            sql = next((line for line in plan.splitlines() if "Mirror SQL:" in line), "")
            assert all(part in sql for part in sql_parts), (plan, sql_parts)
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

    def compare_report(query, *sql_parts, setup=""):
        strict = setup + "SET prism.require_mirror=on; "
        native = node.pg(setup + query)
        mirror = node.pg(strict + query)
        assert mirror == native, (query, mirror, native)
        assert_remote(node.pg(strict + EXPLAIN + query), *sql_parts)

    def describe(options, query):
        return node.pg(f"{options};\n{query}\n\\gdesc\n")

    def reject(sql, message):
        args = [node.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *node.connection, "-d", "postgres"]
        result = run(args, sql, check=False)
        assert result.returncode and message in result.stderr, result.stderr

    def query_error(query, mode):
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
            CREATE TABLE fees(id integer PRIMARY KEY, fee_time timestamp,
                              fee_time_tz timestamptz, total_cost numeric(12,4));
            CREATE TABLE percentile_fees(id integer PRIMARY KEY, dept integer, cost numeric(12,4),
                                          wide numeric(30,6), units smallint);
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
            INSERT INTO fees VALUES
                (1, '2024-01-31 23:59:59.999999', '2024-02-01 00:00:00+00', 1.2500),
                (2, '2024-02-01 00:00:00', '2024-11-03 08:30:00+00', 2.5000),
                (3, '2024-02-29 12:00:00', '2024-11-03 09:30:00+00', 3.1250),
                (4, '1969-12-31 23:59:59.999999', '2024-03-10 10:02:03.987654+00', -4.5050),
                (5, NULL, NULL, NULL),
                (6, 'infinity', 'infinity', 6.0000),
                (7, '-infinity', '-infinity', 7.0000);
            INSERT INTO percentile_fees
            SELECT id,id%4,id,
                   (1000000000000000000000.001+id*0.000001)*(CASE WHEN id%2=0 THEN 1 ELSE -1 END),id
            FROM generate_series(1,50) AS s(id);
            INSERT INTO percentile_fees VALUES (51,NULL,NULL,NULL,NULL);
            BEGIN;
            SELECT prism.create_mirror('sales');
            SELECT prism.create_mirror('customers');
            SELECT prism.create_mirror('branch.sales');
            SELECT prism.create_mirror('divisions');
            SELECT prism.create_mirror('fees');
            SELECT prism.create_mirror('percentile_fees');
            COMMIT;
            GRANT SELECT (id,customer) ON sales TO analyst;
        """)
        wait_for(lambda: node.pg("SELECT count(*) FROM prism.status WHERE state='ready'"), "6")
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
        monthly = ("SELECT date_trunc('month', fee_time)::date AS fee_month, count(*) AS detail_rows, "
                   "sum(total_cost) AS total_amount FROM fees GROUP BY 1 ORDER BY 1 NULLS LAST")
        compare("monthly grouping with timestamp-to-date cast", monthly, ("date_trunc(", "GROUP BY"))
        assert describe("SET prism.require_mirror=on", monthly).splitlines() == [
            "fee_month|date", "detail_rows|bigint", "total_amount|numeric"
        ]
        zoned = "SELECT fee_time_tz::date FROM fees WHERE id=1"
        los_angeles = "SET TimeZone='America/Los_Angeles'; "
        assert node.pg(los_angeles + zoned) == "2024-01-31"
        compare_report(zoned, setup=los_angeles)
        compare_report("SELECT id, fee_time_tz::timestamp, fee_time::timestamptz, "
                       "fee_time::date::timestamptz, fee_time_tz AT TIME ZONE 'Asia/Shanghai', "
                       "date_trunc('hour',fee_time_tz), date_trunc('week',fee_time_tz), "
                       "date_trunc('day',fee_time_tz,'Asia/Shanghai'), "
                       "extract(dow FROM fee_time_tz) FROM fees ORDER BY id", setup=los_angeles)
        compare_report("""SELECT id,to_char(fee_time_tz,'YYYY-MM-DD"T"HH24:MI:SS.MS'),
                           to_char(fee_time,'IYYY-IW-ID Dy Mon HH12:MI:SS.US AM')
                           FROM fees ORDER BY id""", setup=los_angeles)
        compare_report("SELECT id,fee_time_tz::date,fee_time::timestamptz, "
                       "date_trunc('hour',fee_time_tz),date_trunc('day',fee_time_tz), "
                       "to_char(fee_time_tz,'YYYY-FMMM-FMDD FMHH24:MI FMDay FMMonth'), "
                       "extract(month FROM fee_time_tz) FROM fees ORDER BY id",
                       setup="SET TimeZone='Asia/Kolkata'; ")
        compare_report("SELECT id,to_char(fee_time,''),to_char(fee_time,'YYY-YY'),"
                       "to_char(CASE WHEN id=1 THEN TIMESTAMP '0001-01-02 BC' ELSE fee_time END, "
                       "'YYYY IYYY-IW-ID') FROM fees ORDER BY id", "make_timestamp(", "isoyear(")
        tz_prepare = ("SET plan_cache_mode=force_generic_plan; PREPARE local_dates AS "
                      "SELECT fee_time_tz::date,to_char(fee_time_tz,'HH24:MI') FROM fees WHERE id=1; ")
        tz_execute = (los_angeles + "EXECUTE local_dates; "
                      "SET TimeZone='Asia/Shanghai'; EXECUTE local_dates;")
        assert node.pg("SET prism.require_mirror=on; " + tz_prepare + tz_execute) == node.pg(tz_prepare + tz_execute)
        compare("distinct aggregate", "SELECT count(DISTINCT customer) FROM sales", ("count(DISTINCT",))
        compare_report("SELECT count(DISTINCT (customer,active)), "
                       "count(DISTINCT (NULL::integer,NULL::text)) FILTER (WHERE id>0) FROM sales",
                       "count(DISTINCT", "FILTER")
        for grouping in ("ROLLUP(customer,active)", "CUBE(customer,active)",
                         "GROUPING SETS ((customer,active),(customer),(),(customer))"):
            compare_report("SELECT customer,active,grouping(customer,active),count(*) FROM sales "
                           f"GROUP BY {grouping} ORDER BY 3,1,2", "GROUPING", grouping.split("(")[0].strip())
        compare_report("SELECT grouping(customer),count(*) FROM sales "
                       "GROUP BY DISTINCT GROUPING SETS ((customer),(),(customer)) ORDER BY 1,2",
                       "GROUPING SETS")
        compare_report("SELECT grouping(customer),count(*) FROM sales WHERE id<0 "
                       "GROUP BY ROLLUP(customer) ORDER BY 1", "ROLLUP")
        compare_report('SELECT DISTINCT ON (customer) customer,id FROM sales '
                       'ORDER BY customer,amount DESC NULLS LAST,memo COLLATE "C",id',
                       "DISTINCT ON", 'COLLATE "C"')
        compare_report("SELECT count(*) AS n FROM sales GROUP BY customer ORDER BY n FETCH FIRST 1 ROW WITH TIES",
                       "QUALIFY rank()")
        compare_report("SELECT id,sum(total_cost) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) "
                       "FROM fees ORDER BY id", "ROWS BETWEEN")
        compare_report("WITH m AS (SELECT date_trunc('month', fee_time)::date AS month, "
                       "sum(total_cost) AS amount FROM fees WHERE id<5 GROUP BY 1) "
                       "SELECT month,sum(amount) OVER (ORDER BY month ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) "
                       "FROM m ORDER BY month", "ROWS BETWEEN")
        compare_report("SELECT round(avg(-total_cost),2),round(avg(id),-1),"
                       "round(avg(total_cost) FILTER (WHERE id<0),2),round(avg(total_cost),NULL) "
                       "FROM fees WHERE id=3", "prism_scale", "sum(", "count(")
        compare_report("WITH s AS (SELECT (100000000000000.0000 + "
                       "CASE id WHEN 2 THEN 0.0001 ELSE 0.0000 END)::numeric(19,4) AS x FROM sales WHERE id<3) "
                       "SELECT stddev_samp(x),stddev_samp(x) FILTER (WHERE x=100000000000000.0000) FROM s",
                       "prism_squares")
        compare_report("SELECT stddev_samp(total_cost),stddev_samp(total_cost) FILTER (WHERE id<0) "
                       "FROM fees", "prism_squares", "FILTER")
        compare_report("SELECT id,count(*) FROM fees WHERE id<=4 GROUP BY id "
                       "HAVING (round(avg(total_cost) FILTER (WHERE id>1),2)=3.13 "
                       "OR round(avg(total_cost) FILTER (WHERE id>1),2)=-4.51) "
                       "AND round(avg(id),-1)=0 ORDER BY id",
                       "HAVING", "prism_pg_numeric", "FILTER")
        discrete = "SELECT percentile_disc(.14) WITHIN GROUP (ORDER BY cost) FROM percentile_fees"
        assert node.pg(discrete) == "8.0000"
        compare_report(discrete, "prism_pg_discrete_decimal18_4")
        multiple = ("SELECT dept,percentile_disc(.50) WITHIN GROUP (ORDER BY cost) AS p50,"
                    "percentile_disc(.95) WITHIN GROUP (ORDER BY cost) AS p95,"
                    "percentile_disc(.99) WITHIN GROUP (ORDER BY cost) AS p99 "
                    "FROM percentile_fees GROUP BY dept ORDER BY p95,dept")
        compare_report(multiple, "::DOUBLE[], false))[1]", "::DOUBLE[], false))[3]")
        pct_plan = node.pg("SET prism.require_mirror=on; " + EXPLAIN + multiple)
        aggregate_lines = [line for line in pct_plan.splitlines() if "Aggregates:" in line]
        assert sum(line.count("prism_pg_discrete_decimal18_4(") for line in aggregate_lines) == 1, pct_plan
        compare_report("SELECT percentile_disc(ARRAY[.99,.14,NULL,.95,.14,0,1]) "
                       "WITHIN GROUP (ORDER BY wide DESC) FILTER (WHERE wide < 0), "
                       "percentile_disc(ARRAY[0,.14,1]) WITHIN GROUP (ORDER BY units) FROM percentile_fees",
                       "prism_pg_discrete_decimal38_6", "prism_pg_discrete_int2", "FILTER")
        for where in ("", " WHERE false"):
            compare_report("SELECT percentile_disc(ARRAY[]::float8[]) WITHIN GROUP (ORDER BY cost), "
                           "percentile_disc(NULL::float8[]) WITHIN GROUP (ORDER BY cost), "
                           "percentile_disc(NULL::float8) WITHIN GROUP (ORDER BY cost) "
                           "FROM percentile_fees" + where, "prism_pg_discrete_decimal18_4")
        compare_report("SELECT percentile_disc(1) WITHIN GROUP (ORDER BY id), "
                       "percentile_disc(0) WITHIN GROUP (ORDER BY id DESC) FROM sales",
                       "prism_pg_discrete_int8")
        compare_report("SELECT dept,percentile_cont(.95) WITHIN GROUP (ORDER BY cost), "
                       "percentile_cont(.14) WITHIN GROUP (ORDER BY wide DESC) FILTER (WHERE wide<0), "
                       "percentile_cont(.63) WITHIN GROUP (ORDER BY units), "
                       "percentile_cont(NULL) WITHIN GROUP (ORDER BY cost) FROM percentile_fees "
                       "GROUP BY dept ORDER BY dept", "prism_pg_continuous_decimal18_4",
                       "prism_pg_continuous_decimal38_6", "prism_pg_continuous_int2", "FILTER")
        compare_report("SELECT percentile_cont(.95) WITHIN GROUP (ORDER BY cost) FROM percentile_fees "
                       "WHERE false", "prism_pg_continuous_decimal18_4")
        compare_report("SELECT id,extract(dow FROM fee_time),extract(isodow FROM fee_time::date),"
                       "to_char(fee_time,'YYYY-MM') FROM fees ORDER BY id", "date_part", "strftime")
        compare_report("SELECT id,date_bin(INTERVAL '15 minutes',fee_time,TIMESTAMP '2000-01-01 00:07') "
                       "FROM fees ORDER BY id", "prism_pg_date_bin")
        compare_report("SELECT id,date_bin(INTERVAL '15 minutes',fee_time_tz,TIMESTAMPTZ '2000-01-01+00') "
                       "FROM fees ORDER BY id", "prism_pg_date_bin_tz", setup=los_angeles)
        compare_report("SELECT d::date,count(f.id) FROM generate_series(TIMESTAMP '2024-01-01',"
                       "TIMESTAMP '2024-04-01',INTERVAL '1 month') s(d) "
                       "LEFT JOIN fees f ON date_trunc('month',f.fee_time)=d GROUP BY 1 ORDER BY 1",
                       "generate_series", "LEFT JOIN")
        compare_report("SELECT s.d,s.n,count(f.id) FROM generate_series(TIMESTAMPTZ '2024-03-08 03:00-08',"
                       "TIMESTAMPTZ '2024-03-12 04:00-07',INTERVAL '1 day','America/Los_Angeles')"
                       " WITH ORDINALITY s(d,n) LEFT JOIN fees f ON date_trunc('day',f.fee_time_tz)=s.d"
                       " GROUP BY 1,2 ORDER BY 2", setup=los_angeles)
        compare_report(r"""SELECT id, (CASE id WHEN 1 THEN 'Äx' WHEN 2 THEN 'äx' ELSE 'a%' END
                          COLLATE "C") ILIKE 'ä_', memo COLLATE "C" NOT ILIKE 'L%' ESCAPE '',
                          'A%' COLLATE "C" ILIKE 'a!%' ESCAPE '!',
                          'a%' COLLATE "C" ILIKE 'aA%' ESCAPE 'A',
                          'A%' COLLATE "C" ILIKE 'a\%',
                          'aXb' COLLATE "C" ILIKE 'a.b',
                          (memo || chr(10)) COLLATE "C" ILIKE 'first_' FROM sales ORDER BY id""",
                       "regexp_full_match")
        compare_report("""WITH m AS MATERIALIZED
                       (SELECT id,CASE id WHEN 1 THEN 'K' WHEN 2 THEN 'K' ELSE memo END AS code FROM sales)
                       SELECT id,code COLLATE "C" ILIKE 'k',code COLLATE "C" NOT ILIKE 'k' FROM m ORDER BY id""",
                       "strlen(", "regexp_full_match")
        node.pg("""DO $$
                   BEGIN
                       CREATE COLLATION prism_en (provider=icu,locale='en-US');
                   EXCEPTION WHEN feature_not_supported THEN
                       NULL;
                   END $$;""")
        host_icu = node.pg("SELECT to_regcollation('public.prism_en') IS NOT NULL") == "t"
        if host_icu and node.pg("SHOW prism.icu_enabled") == "on":
            node.pg("CREATE COLLATION prism_tr (provider=icu,locale='tr-TR');")
            compare_report("""WITH labels AS (SELECT id,CASE id WHEN 1 THEN 'ΟΣ' WHEN 2 THEN 'ος'
                               WHEN 3 THEN 'Äx' WHEN 4 THEN 'FIRST' ELSE 'a%' END AS label FROM sales)
                               SELECT id,label COLLATE prism_en ILIKE 'ος',
                               label COLLATE prism_en NOT ILIKE 'ä_',
                               label COLLATE prism_en ILIKE 'first',
                               label COLLATE prism_en ILIKE 'a!%' ESCAPE '!'
                               FROM labels ORDER BY id""", "prism_pg_icu_lower", " ILIKE ", "like_escape")
            compare_report("""SELECT id,(CASE id WHEN 1 THEN 'I' WHEN 2 THEN 'İ' ELSE memo END
                               COLLATE prism_tr) ILIKE 'ı' FROM sales ORDER BY id""", "prism_pg_icu_lower")
            icu_prepare = ("SET plan_cache_mode=force_generic_plan; PREPARE icu_match(text) AS "
                           "SELECT id,memo COLLATE prism_en ILIKE $1 ESCAPE '!' FROM sales ORDER BY id; ")
            icu_calls = "EXECUTE icu_match('F_RST'); EXECUTE icu_match(NULL); EXECUTE icu_match('f!_rst');"
            assert node.pg("SET prism.require_mirror=on; " + icu_prepare + icu_calls) == node.pg(icu_prepare + icu_calls)
        elif host_icu:
            # A package built without ICU can be installed on an ICU-capable host.
            icu = "SELECT id FROM sales WHERE memo COLLATE prism_en ILIKE 'F%' ORDER BY id"
            assert node.pg("SET prism.enabled=on; " + icu) == node.pg(icu) == "1"
            assert MIRROR not in node.pg("SET prism.enabled=on; " + EXPLAIN + icu)
            assert query_error(icu, "SET prism.require_mirror=on; ")[0] == "55000"
        find_report = ('SET plan_cache_mode=force_generic_plan; PREPARE find_report(text) AS '
                       'SELECT id,memo COLLATE "C" ILIKE $1 AS match FROM sales ORDER BY id; ')
        calls = "EXECUTE find_report('f_rst'); EXECUTE find_report(NULL); EXECUTE find_report('%l%');"
        assert node.pg("SET prism.require_mirror=on; " + find_report + calls) == node.pg(find_report + calls)
        assert MIRROR in node.pg("SET prism.require_mirror=on; " + find_report + EXPLAIN + "EXECUTE find_report('f_rst');")
        for unsupported in (
            "SELECT to_char(fee_time,'TMMonth') FROM fees",
            "SELECT id%2,count(*) FROM fees GROUP BY 1 HAVING stddev_samp(total_cost)>0",
            "SELECT id,sum(total_cost) OVER (ORDER BY id RANGE BETWEEN 2 PRECEDING AND CURRENT ROW) FROM fees",
            "SELECT id FROM sales ORDER BY id FETCH FIRST 1 ROW WITH TIES",
            "SELECT count(*) FROM sales GROUP BY customer ORDER BY customer FETCH FIRST 1 ROW WITH TIES",
            "SELECT count(*) AS n FROM sales GROUP BY customer ORDER BY n OFFSET 1 FETCH FIRST 1 ROW WITH TIES",
            'SELECT id FROM sales WHERE memo COLLATE "C" ILIKE memo',
            "SELECT percentile_cont(ARRAY[.5,.95]) WITHIN GROUP (ORDER BY cost) FROM percentile_fees",
            "SELECT percentile_disc(random()) WITHIN GROUP (ORDER BY cost) FROM percentile_fees",
            "SELECT percentile_disc('[2:3]={0,1}'::float8[]) WITHIN GROUP (ORDER BY cost) FROM percentile_fees",
        ):
            assert "PrismMirrorScan" not in node.pg("SET prism.enabled=on; EXPLAIN (COSTS OFF) " + unsupported)
        compare("widened integer sum", "SELECT sum(customer) FROM sales", ("sum(customer)",))
        compare("inner join and aggregate",
                "SELECT c.region,count(*),sum(s.amount) FROM sales s JOIN customers c ON s.customer=c.id "
                "WHERE s.id > 1 GROUP BY c.region ORDER BY c.region",
                ("JOIN", "GROUP BY", "WHERE"))
        compare("left join", "SELECT s.id,c.region FROM sales s LEFT JOIN customers c ON s.customer=c.id ORDER BY s.id",
                ("LEFT JOIN",))
        compare("join with an unmirrored relation",
                "SELECT s.id,h.flag FROM sales s JOIN heap_only h ON s.customer=h.id ORDER BY s.id")
        hybrid = ("SELECT h.id,h.flag,a.n,a.total,a.mean FROM heap_only h LEFT JOIN "
                  "(SELECT customer,count(*) AS n,sum(amount) AS total,avg(amount) AS mean "
                  "FROM sales WHERE id>1 GROUP BY customer) a "
                  "ON h.id=a.customer AND a.n>0 AND a.total IS NOT NULL ORDER BY h.id")
        hybrid_mode = ("SET prism.enabled=on; SET prism.cost_pg_units_per_ms=1; "
                       "SET prism.cost_cold_startup_ms=0; SET prism.cost_warm_startup_ms=0; ")
        expected = node.pg(hybrid)
        assert node.pg(hybrid_mode + hybrid) == expected
        hybrid_plan = node.pg(hybrid_mode + EXPLAIN + hybrid)
        assert_remote(hybrid_plan, "GROUP BY", "struct_pack(", "WHERE")
        assert "Join" in hybrid_plan and "heap_only" in hybrid_plan, hybrid_plan
        assert "heap_only" not in next(line for line in hybrid_plan.splitlines() if "Mirror SQL:" in line)
        hybrid_filtered = hybrid.replace("ORDER BY h.id", "WHERE a.total>10 ORDER BY h.id")
        assert node.pg(hybrid_mode + hybrid_filtered) == node.pg(hybrid_filtered)
        assert_remote(node.pg(hybrid_mode + EXPLAIN + hybrid_filtered), "WHERE", "HAVING")
        unavailable = hybrid_mode + "SET prism.min_lsn='100/0'; "
        assert node.pg(unavailable + hybrid) == expected
        hybrid_fallback = node.pg(unavailable + EXPLAIN + hybrid)
        assert "PrismMirrorScan" in hybrid_fallback and HEAP in hybrid_fallback, hybrid_fallback
        reject("\\set VERBOSITY verbose\nSET prism.require_mirror=on; " + hybrid, "55000")
        auto_hybrid = ("SELECT h.id,h.flag,count(s.amount),sum(s.amount),avg(s.amount) "
                       "FROM heap_only h JOIN sales s ON h.id=s.customer "
                       "WHERE s.id>1 AND h.flag>=1 GROUP BY h.id ORDER BY 1")
        assert node.pg(hybrid_mode + auto_hybrid) == node.pg(auto_hybrid)
        auto_plan = node.pg(hybrid_mode + EXPLAIN + auto_hybrid)
        assert_remote(auto_plan, "GROUP BY", "struct_pack(", "WHERE")
        assert "heap_only" in auto_plan, auto_plan
        assert node.pg(unavailable + auto_hybrid) == node.pg(auto_hybrid)
        node.pg("CREATE TABLE dept_names(id integer PRIMARY KEY, name text, enabled bool); "
                "INSERT INTO dept_names VALUES (0,'Disabled',false),(1,'Shared',true),"
                "(2,NULL,true),(3,'Shared',true),(99,'No facts',true);")
        name_rollup = (
            "SELECT d.name,count(*),count(s.amount),sum(s.amount),avg(s.amount),"
            "sum(s.amount) FILTER (WHERE s.active),avg(s.amount) FILTER (WHERE s.active),"
            "count(*) FILTER (WHERE s.id<0) FROM sales s JOIN dept_names d ON d.id=s.customer "
            "WHERE d.enabled AND s.id>0 GROUP BY d.name ORDER BY d.name NULLS LAST"
        )
        name_native = node.pg(name_rollup)
        assert name_native == "Shared|3|3|42|14.0000000000000000|35|17.5000000000000000|0\n|1|0|||||0"
        assert node.pg(hybrid_mode + name_rollup) == name_native
        assert describe(hybrid_mode, name_rollup) == describe("SET prism.enabled=off", name_rollup)
        name_plan = node.pg(hybrid_mode + EXPLAIN + name_rollup)
        assert_remote(name_plan, "GROUP BY", "count(", "sum(", "FILTER")
        assert "Group Key: d.name" in name_plan and "Join" in name_plan, name_plan
        name_having = name_rollup.replace("GROUP BY d.name", "GROUP BY d.name HAVING sum(s.amount)>40")
        assert node.pg(hybrid_mode + name_having) == node.pg(name_having) == name_native.splitlines()[0]
        assert_remote(node.pg(hybrid_mode + EXPLAIN + name_having), "GROUP BY")
        assert node.pg(unavailable + name_rollup) == name_native
        reject("\\set VERBOSITY verbose\nSET prism.require_mirror=on; " + name_rollup, "55000")
        left_rollup = name_rollup.replace("JOIN dept_names", "LEFT JOIN dept_names").replace(
            "WHERE d.enabled AND s.id>0", "WHERE s.id>0"
        )
        left_native = node.pg(left_rollup)
        assert left_native == "Shared|3|3|42|14.0000000000000000|35|17.5000000000000000|0\n|2|1|9|9.0000000000000000|||0"
        assert node.pg(hybrid_mode + left_rollup) == left_native
        left_plan = node.pg(hybrid_mode + EXPLAIN + left_rollup)
        assert_remote(left_plan, "GROUP BY", "sum(")
        assert "Left Join" in left_plan or "Right Join" in left_plan, left_plan
        left_null_names = left_rollup.replace("WHERE s.id>0", "WHERE s.id>0 AND d.name IS NULL")
        assert node.pg(hybrid_mode + left_null_names) == left_native.splitlines()[-1]
        assert_remote(node.pg(hybrid_mode + EXPLAIN + left_null_names), "GROUP BY")
        decimal_rollup = (
            "SELECT d.name,sum(f.cost) AS total,avg(f.cost) AS mean,round(avg(f.cost),2) "
            "FROM dept_names d JOIN percentile_fees f ON d.id=f.dept "
            "WHERE d.enabled GROUP BY d.name HAVING avg(f.cost)>0 ORDER BY mean,d.name"
        )
        assert node.pg(hybrid_mode + decimal_rollup) == node.pg(decimal_rollup)
        decimal_plan = node.pg(hybrid_mode + EXPLAIN + decimal_rollup)
        assert_remote(decimal_plan, "GROUP BY", "sum(", "count(")
        assert "Group Key: d.name" in decimal_plan, decimal_plan
        distinct_rollup = ("SELECT d.name,count(DISTINCT s.active) FROM sales s "
                           "JOIN dept_names d ON d.id=s.customer GROUP BY d.name")
        assert "PrismMirrorScan" not in node.pg(hybrid_mode + EXPLAIN + distinct_rollup)
        unsafe_filter = ("SELECT d.name,count(*) FILTER (WHERE 1/(s.id-5)>0) FROM sales s "
                         "JOIN dept_names d ON d.id=s.customer GROUP BY d.name ORDER BY d.name")
        assert node.pg(hybrid_mode + unsafe_filter) == node.pg(unsafe_filter)
        assert "PrismMirrorScan" not in node.pg(hybrid_mode + EXPLAIN + unsafe_filter)
        print("PASS: dictionary name groups with INNER and LEFT JOIN, exact AVG, FILTER and HAVING", flush=True)
        hybrid_cache = ("SET plan_cache_mode=force_generic_plan; PREPARE dept_report AS "
                        + auto_hybrid.replace("GROUP BY h.id", "GROUP BY h.id,h.flag") + "; ")
        replanned = node.pg(hybrid_mode + hybrid_cache
                            + EXPLAIN + "EXECUTE dept_report; "
                            + "ALTER TABLE heap_only DROP CONSTRAINT heap_only_pkey; "
                            + EXPLAIN + "EXECUTE dept_report; "
                            + "ALTER TABLE heap_only ADD PRIMARY KEY (id);")
        assert replanned.count(MIRROR) == 1, replanned
        node.pg("CREATE ROLE hybrid_reader; GRANT prism_analytics TO hybrid_reader;"
                "GRANT SELECT ON sales TO hybrid_reader;")
        reject(hybrid_mode + "SET ROLE hybrid_reader; " + auto_hybrid, "permission denied for table heap_only")
        node.pg("GRANT SELECT ON heap_only TO hybrid_reader;")
        assert node.pg(hybrid_mode + "SET ROLE hybrid_reader; " + auto_hybrid) == node.pg(auto_hybrid)
        node.pg("CREATE TABLE memo_lookup(code varchar(80) PRIMARY KEY, label text); "
                "INSERT INTO memo_lookup VALUES ('first','duplicate'),('O''Reilly','duplicate'),('unused','empty');")
        text_hybrid = ("SELECT d.code,d.label,sum(s.amount) FROM sales s JOIN memo_lookup d ON s.memo=d.code "
                       "GROUP BY d.code ORDER BY d.code")
        assert node.pg(hybrid_mode + text_hybrid) == node.pg(text_hybrid)
        assert_remote(node.pg(hybrid_mode + EXPLAIN + text_hybrid), "GROUP BY")
        scalar_hybrid = (
            "SELECT f.customer,(SELECT h.flag FROM heap_only h WHERE h.id=f.customer) AS flag,"
            "count(*),sum(f.amount) FROM sales f GROUP BY f.customer ORDER BY 1 NULLS LAST"
        )
        assert node.pg(hybrid_mode + scalar_hybrid) == node.pg(scalar_hybrid)
        scalar_plan = node.pg(hybrid_mode + EXPLAIN + scalar_hybrid)
        assert_remote(scalar_plan, "GROUP BY")
        assert "SubPlan" in scalar_plan and "heap_only" in scalar_plan, scalar_plan
        assert "heap_only" not in next(line for line in scalar_plan.splitlines() if "Mirror SQL:" in line)
        assert node.pg(unavailable + scalar_hybrid) == node.pg(scalar_hybrid)
        scalar_hidden_key = scalar_hybrid.replace("SELECT f.customer,", "SELECT ", 1).replace(
            "ORDER BY 1", "ORDER BY f.customer"
        )
        assert node.pg(hybrid_mode + scalar_hidden_key) == node.pg(scalar_hidden_key)
        assert_remote(node.pg(hybrid_mode + EXPLAIN + scalar_hidden_key), "GROUP BY")
        reject("\\set VERBOSITY verbose\nSET prism.require_mirror=on; " + scalar_hybrid, "55000")

        node.pg("CREATE TABLE duplicate_dict(id integer, flag integer); "
                "INSERT INTO duplicate_dict VALUES (1,10),(1,20); VACUUM ANALYZE duplicate_dict;")
        duplicate_lookup = scalar_hybrid.replace("heap_only", "duplicate_dict")
        planned = node.pg(hybrid_mode + "EXPLAIN (VERBOSE, COSTS OFF) " + duplicate_lookup)
        assert "PrismMirrorScan" in planned and "SubPlan" in planned, planned
        reject("\\set VERBOSITY verbose\n" + duplicate_lookup, "21000")
        reject("\\set VERBOSITY verbose\n" + hybrid_mode + duplicate_lookup, "21000")
        print("PASS: hybrid aggregates, PostgreSQL join, permissions, cached plan, and freshness fallback", flush=True)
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
        prefer = "SET prism.enabled=on; "
        compare_report("SELECT trim(chr(160)||memo||chr(160)), ltrim(chr(160)||memo), "
                       "rtrim(memo||chr(160)), trim(' '||memo||' ') FROM sales ORDER BY id",
                       "trim(", "ltrim(", "rtrim(")
        compare_report("SELECT to_hex(a4),to_hex(a8),to_hex(a4-1) FROM divisions WHERE id<8 ORDER BY id",
                       "lower(right(to_hex(")
        compare_report("SELECT split_part(memo,'e',1),ntile(2) OVER (ORDER BY id) FROM sales ORDER BY id",
                       "split_part(", "ntile(")
        for query in (
            "SELECT date_trunc('century',fee_time) FROM fees WHERE id<5 ORDER BY id",
            "SELECT ntile(id) OVER (ORDER BY id) FROM divisions ORDER BY id",
            "SELECT id >> 33 FROM divisions ORDER BY id",
        ):
            assert node.pg(prefer + query) == node.pg(native + query), query
            assert query_error(query, strict)[0] == "55000", query
        invalid_field = "SELECT split_part(memo,'_',0) FROM sales"
        assert query_error(invalid_field, prefer) == query_error(invalid_field, native)
        assert query_error(invalid_field, strict)[0] == "55000"
        for query, width in (
            ("SELECT id FROM divisions WHERE id + 2147483647 > 2147483640", "integer"),
            ("SELECT a2 + b2 FROM divisions WHERE id=7", "smallint"),
            ("SELECT a4 - 1 FROM divisions WHERE id=8", "integer"),
            ("SELECT a8 * 2 FROM divisions WHERE id=7", "bigint"),
            ("SELECT (a4 + 1) - 1 FROM divisions WHERE id=7", "integer"),
        ):
            expected = ("22003", f"{width} out of range")
            for mode in (native, prefer, strict):
                assert query_error(query, mode) == expected, (query, mode)
        print("PASS: checked integer arithmetic, whitespace, hex, and expression fallback", flush=True)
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
            assert query_error(zero, strict) == query_error(zero, native) == ("22012", "division by zero"), zero
            if left >= right:
                overflow = f"SELECT a{left} / b{right} FROM divisions WHERE id=8"
                expected = ("22003", f"{widths[left]} out of range")
                assert query_error(overflow, strict) == query_error(overflow, native) == expected, overflow
        zero = "SELECT a8 / b8 FROM divisions WHERE id=9"
        overflow = "SELECT a8 / b8 FROM divisions WHERE id=8"
        assert query_error(EXPLAIN + zero, strict) == ("22012", "division by zero")
        assert query_error(EXPLAIN + overflow, strict) == ("22003", "bigint out of range")
        assert query_error(zero, "SET prism.enabled=on; ") == ("22012", "division by zero")
        print("PASS: integer division pushdown, all nine type pairs, zero, and overflow", flush=True)

        custom_function = "SELECT plus_ten(id) FROM sales ORDER BY id"
        assert node.pg("SET prism.enabled=on; " + custom_function) == node.pg(custom_function)
        assert MIRROR not in node.pg("SET prism.enabled=on; " + EXPLAIN + custom_function)
        unbound = "SELECT id,quote_ident(memo) FROM sales ORDER BY id"
        assert node.pg("SET prism.enabled=on; " + unbound) == node.pg(unbound)
        # A failed profiling probe must restore the executor's memory context.
        unbound_plan = node.pg("SET prism.enabled=on; " + EXPLAIN + unbound + "; SELECT count(*) FROM sales;")
        assert HEAP in unbound_plan and "could not start" in unbound_plan, unbound_plan
        assert unbound_plan.endswith("\n5"), unbound_plan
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
        node.pg("CREATE TABLE percentile_budget(id integer PRIMARY KEY); "
                "INSERT INTO percentile_budget SELECT i FROM generate_series(1,180000) s(i); "
                "SELECT prism.create_mirror('percentile_budget');")
        wait_for(lambda: node.pg("SELECT state FROM prism.status WHERE source='percentile_budget'::regclass"),
                 "ready")
        budget_query = "SELECT percentile_disc(.95) WITHIN GROUP (ORDER BY id) FROM percentile_budget;"
        compare_report(budget_query, "prism_pg_discrete_int4")
        expected = node.pg(budget_query)
        node.pg("ALTER SYSTEM SET prism.percentile_memory = '1MB'; SELECT pg_reload_conf();")
        args = [node.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *node.connection, "-d", "postgres"]
        wait_for(lambda: run(args, strict + budget_query, check=False).returncode != 0, True)
        reject("\\set VERBOSITY verbose\n" + strict + budget_query, "55000")
        assert node.pg("SET prism.enabled=on; " + budget_query) == expected
        assert node.pg(strict + discrete) == "8.0000"
        node.pg("ALTER SYSTEM RESET prism.percentile_memory; SELECT pg_reload_conf();")
        wait_for(lambda: run(args, strict + budget_query, check=False).returncode == 0, True)
        print("PASS: exact percentile rank, shared state, and memory fallback", flush=True)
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
