#!/usr/bin/env python3
"""Check TPC-H query routing and results on a disposable SF 0.01 fixture."""

import argparse
import json
from pathlib import Path
import re
import tempfile

from recovery import Node
from smoke import run, wait_for


TABLES = ("region", "nation", "part", "supplier", "partsupp", "customer", "orders", "lineitem")
STRICT = "SET prism.require_mirror=on;\n"
MIRROR = "Shared DuckDB via pg_duckdb and Quack"
REMOTE_AVERAGE = "system.main.prism_pg_numeric_avg(sum("
SHOW_NULL = "\\pset null '<NULL>'\n"


def mirror_result(node, query, mirror_sql=None, *, filters=None, show_null=False):
    options = "FORMAT JSON, VERBOSE" if mirror_sql or filters is not None else "FORMAT JSON"
    plan = json.loads(node.pg(STRICT + f"EXPLAIN ({options}) " + query))[0]["Plan"]
    assert plan.get("Custom Plan Provider") == "PrismMirrorScan", plan
    assert plan.get("Execution") == MIRROR, plan
    sql = plan.get("Mirror SQL", "")
    if mirror_sql:
        assert mirror_sql in sql, plan
    if filters is not None:
        assert sql.count("FILTER (WHERE ") == filters, plan
    return node.pg(STRICT + (SHOW_NULL if show_null else "") + query)


def check_expression_boundaries(node):
    node.pg("""
        CREATE TABLE expression_fixture(id int PRIMARY KEY, amount numeric(15,2),
                                        label varchar(12), day date, event_at timestamp);
        INSERT INTO expression_fixture VALUES
            (1, 1.00, 'a', DATE '0001-01-01 BC', TIMESTAMP '2024-01-01 01:02:03.123456'),
            (2, 1.01, 'b', DATE '2024-01-01', TIMESTAMP '2024-01-01 20:15:59.000001'),
            (3, NULL, NULL, NULL, NULL);
        SELECT prism.create_mirror('expression_fixture');
    """)
    wait_for(lambda: node.pg("SELECT state FROM prism.status "
                             "WHERE source='expression_fixture'::regclass;"), "ready")
    examples = (
        "SELECT avg(amount) FILTER (WHERE id > 0), avg(DISTINCT amount) FROM expression_fixture;",
        "SELECT avg(amount) FROM expression_fixture WHERE id = 3;",
        "SELECT avg(id::smallint), avg(id), avg(id::bigint) FROM expression_fixture WHERE id <= 2;",
        "SELECT sum(amount)/3.0, sum(amount)*0.0001000000 FROM expression_fixture;",
        "SELECT id, EXTRACT(YEAR FROM day), day >= DATE '0001-01-01 BC' "
        "FROM expression_fixture ORDER BY id;",
        "SELECT id, EXTRACT(MINUTE FROM event_at), date_trunc('minute', event_at) "
        "FROM expression_fixture ORDER BY id;",
        "SELECT id, regexp_replace(label || E'\\nmore', '^(.+)$', 'matched') "
        "FROM expression_fixture ORDER BY id;",
        "SELECT id, label IN ('b', NULL), label NOT IN ('a', NULL), "
        "CASE label WHEN 'b' THEN 2 ELSE 1 END FROM expression_fixture ORDER BY id;",
        "SELECT id FROM expression_fixture WHERE id <= 2 "
        "UNION SELECT id FROM expression_fixture WHERE id >= 2 ORDER BY id;",
        "SELECT e.id, coalesce(e.amount, 0.00) FROM expression_fixture e "
        "JOIN (VALUES (1), (3)) AS k(id) USING (id) ORDER BY e.id;",
        "SELECT bool_and(label IS DISTINCT FROM 'b'), bool_or(nullif(label,'b') || '!' = 'a!') "
        "FROM expression_fixture;",
    )
    for query in examples:
        native = node.pg(query)
        actual = mirror_result(node, query)
        assert actual == native, (query, native, actual)
    filtered = ("SELECT count(*) FILTER (WHERE id > 1), sum(id) FILTER (WHERE label = 'b') "
                "FROM expression_fixture;")
    assert mirror_result(node, filtered, filters=2) == node.pg(filtered) == "2|2"
    assert mirror_result(node, examples[0], filters=2) == node.pg(examples[0])
    predicate = ("SELECT avg(amount) FILTER (WHERE id <> 2) = 1.00, "
                 "avg(amount) FILTER (WHERE id = 2) = 1.01 FROM expression_fixture;")
    assert mirror_result(node, predicate, REMOTE_AVERAGE, filters=4) == node.pg(predicate) == "t|t"
    empty_filter = ("SELECT count(*) FILTER (WHERE id < 0), sum(id) FILTER (WHERE id < 0), "
                    "avg(amount) FILTER (WHERE id < 0) = 0 FROM expression_fixture;")
    assert (mirror_result(node, empty_filter, REMOTE_AVERAGE, filters=4, show_null=True)
            == node.pg(SHOW_NULL + empty_filter) == "0|<NULL>|<NULL>")
    prepared = ("SET plan_cache_mode=force_generic_plan; "
                "PREPARE decimal_floor(numeric) AS SELECT id FROM expression_fixture "
                "WHERE amount >= $1 ORDER BY id; ")
    execute = "EXECUTE decimal_floor(1.001);"
    assert node.pg(STRICT + prepared + execute) == node.pg(prepared + execute) == "2"
    profile = json.loads(node.pg(
        STRICT + "EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) " + examples[0]
    ))[0]["Plan"]
    assert profile["PostgreSQL Numeric Finalization"] is True and profile["Actual Rows"] == 1
    assert profile["DuckDB Plan"]["Profiled"] is False
    try:
        node.pg("\\set VERBOSITY verbose\nSET prism.enabled=on; "
                "SELECT sum(amount) / 0.00 FROM expression_fixture;")
    except RuntimeError as error:
        assert "22012" in str(error), str(error)
    else:
        raise AssertionError("numeric division by zero did not raise the PostgreSQL error")
    print(f"PASS: {len(examples)} additional expressions, aggregate FILTER, numeric binding and EXPLAIN",
          flush=True)


def check_predicate_averages(node):
    node.pg("""
        CREATE TABLE average_fixture(id int PRIMARY KEY, grp int,
                                     amount numeric(38,20), tiny numeric(38,30));
        INSERT INTO average_fixture VALUES
            (1, 1, 1.00000000000000000000, NULL),
            (2, 1, 1.00000000000000000001, NULL),
            (3, 1, NULL, NULL),
            (4, 2, -1.00000000000000000000, NULL),
            (5, 2, -1.00000000000000000001, NULL),
            (6, 3, 0.01000000000000000000, NULL),
            (7, 3, 0.00000000000000000000, NULL),
            (8, 3, 0.00000000000000000000, NULL),
            (9, 4, NULL, NULL),
            (10, 5, 100000000000000, 0.000000000000000000000000000001),
            (11, 6, 9.99999999999999999999, NULL),
            (12, 6, 10.00000000000000000000, NULL),
            (13, 7, -2.00, NULL),
            (14, 7, 2.00, NULL),
            (15, 8, 1.00000000000000000000, NULL);
        CREATE TABLE average_widths(id int PRIMARY KEY, small numeric(4,2),
                                    medium numeric(9,2), wide numeric(38,30));
        INSERT INTO average_widths
        SELECT i, 1.01, 12345.67, CASE WHEN i <= 2 THEN 60000000.00 ELSE 0.01 END
        FROM generate_series(1, 9) AS s(i);
        SELECT prism.create_mirror('average_fixture');
        SELECT prism.create_mirror('average_widths');
    """)
    wait_for(lambda: node.pg("SELECT count(*) FROM prism.status WHERE state='ready' "
                             "AND source IN ('average_fixture'::regclass,'average_widths'::regclass);"), "2")
    widths = """
        SELECT avg(DISTINCT small) FILTER (WHERE id < 9) = 1.01,
               avg(medium) = 12345.67,
               avg(wide) = 0.01 FROM average_widths WHERE id > 2;
    """
    assert mirror_result(node, widths, REMOTE_AVERAGE, filters=2) == node.pg(widths) == "t|t|t"
    query = """
        SELECT grp FROM average_fixture WHERE grp <> 5 GROUP BY grp
        HAVING avg(amount) = CASE grp
            WHEN 1 THEN 1.00000000000000000001
            WHEN 2 THEN -1.00000000000000000001
            WHEN 3 THEN 0.00333333333333333333
            WHEN 6 THEN 10.00000000000000000000
            ELSE 0.00 END
        ORDER BY grp;
    """
    assert mirror_result(node, query, REMOTE_AVERAGE) == node.pg(query) == "1\n2\n3\n6\n7"
    correlated = """
        SELECT a.id FROM average_fixture a WHERE a.grp < 5 AND a.amount < (
            SELECT 0.2 * avg(b.amount) FILTER (WHERE b.id > 0)
            FROM average_fixture b WHERE a.grp = b.grp
        ) ORDER BY a.id;
    """
    assert mirror_result(node, correlated, REMOTE_AVERAGE, filters=2) == node.pg(correlated) == "4\n5\n7\n8"
    prepared = ("SET plan_cache_mode=force_generic_plan; PREPARE avg_filter(numeric) AS " +
                correlated.replace("0.2 * avg", "$1 * avg") + "EXECUTE avg_filter(0.2);")
    assert node.pg(STRICT + prepared) == node.pg(prepared) == "4\n5\n7\n8"

    edge = "SELECT avg(amount) = 1.00000000000000000001 FROM average_fixture WHERE grp = 1;"
    assert mirror_result(node, edge, REMOTE_AVERAGE) == node.pg(edge) == "t"

    sorted_averages = (
        "SELECT grp,avg(amount) AS mean FROM average_fixture WHERE grp <> 5 "
        "GROUP BY grp ORDER BY mean DESC NULLS LAST, grp DESC;",
        "SELECT grp FROM average_fixture WHERE grp <> 5 "
        "GROUP BY grp ORDER BY avg(amount) DESC NULLS LAST, grp;",
        "SELECT grp,avg(DISTINCT id) FILTER (WHERE grp < 4) AS mean "
        "FROM average_fixture GROUP BY grp ORDER BY 2 DESC NULLS LAST, grp;",
        # Equal means with different SUM/COUNT pairs must use the next key.
        "SELECT grp,avg(CASE WHEN grp = 4 THEN 8 ELSE 4 END) AS mean "
        "FROM average_fixture WHERE grp IN (1, 2, 4) AND id <> 5 "
        "GROUP BY grp ORDER BY mean, grp;",
    )
    for query in sorted_averages:
        assert mirror_result(node, query, "system.main.prism_pg_numeric_avg(") == node.pg(query), query

    overflows = (
        "SELECT avg(amount) > 0 FROM average_fixture WHERE grp = 5;",
        "SELECT avg(tiny) > 0 FROM average_fixture WHERE grp = 5;",
        "SELECT avg(wide) = 60000000.00 FROM average_widths WHERE id <= 2;",
    )
    for query in overflows:
        assert node.pg("SET prism.enabled=on;\n" + query) == node.pg(query) == "t"
        try:
            node.pg("\\set VERBOSITY verbose\n" + STRICT + query)
        except RuntimeError as error:
            assert "55000" in str(error) and "not eligible for mirror" not in str(error), str(error)
        else:
            raise AssertionError(f"required mirror mode accepted an unrepresentable decimal: {query}")
    print("PASS: exact AVG predicates and sorting, NULLs, generic-plan binding and checked overflow", flush=True)


def check_q17_with_sales(node, query):
    lsn = node.pg("""
        BEGIN;
        UPDATE part SET p_brand = 'Brand#23', p_container = 'MED BOX' WHERE p_partkey = 1;
        INSERT INTO lineitem
        SELECT l.l_orderkey, 1, l.l_suppkey, extra.line, extra.qty, 70.00,
               l.l_discount, l.l_tax, l.l_returnflag, l.l_linestatus, l.l_shipdate,
               l.l_commitdate, l.l_receiptdate, l.l_shipinstruct, l.l_shipmode, l.l_comment
        FROM (SELECT * FROM lineitem ORDER BY l_orderkey, l_linenumber LIMIT 1) l
        CROSS JOIN (VALUES (200, 1.00), (201, 100.00)) extra(line, qty);
        COMMIT;
        SELECT pg_current_wal_flush_lsn();
    """)
    wait_for(lambda: node.pg(f"SELECT prism.wait_until_applied('{lsn}', 500);"), "t")
    native = node.pg(query)
    assert native and mirror_result(node, query, REMOTE_AVERAGE) == native
    print(f"PASS: Q17 with non-NULL revenue after CDC, result={native}", flush=True)


def check_tpch(node, duckdb, extension, upstream):
    ddl = (upstream / "scripts/tpch/schemas/create-schema-pk.sql").read_text()
    # DBGEN produces varying-width strings. Use supported PostgreSQL column types.
    ddl = re.sub(r"\bchar(?=\()", "varchar", ddl, flags=re.IGNORECASE)
    queries = upstream / "third_party/duckdb/extension/tpch/dbgen/queries"
    files = [queries / f"q{number:02d}.sql" for number in range(1, 23)]
    reports = []
    try:
        node.initialize()
        node.start()
        node.pg("CREATE EXTENSION pg_prism CASCADE;\n" + ddl)
        with tempfile.TemporaryDirectory(prefix="data-", dir=node.data.parent) as path:
            directory = Path(path)
            (directory / "extensions").mkdir()
            sql = (
                f"SET extension_directory='{directory / 'extensions'}';\n"
                + (f"LOAD '{extension}';\n" if extension else "INSTALL tpch; LOAD tpch;\n")
                + "CALL dbgen(sf=0.01);\n"
                + "".join(
                    f"COPY {name} TO '{directory / (name + '.csv')}' (FORMAT CSV, HEADER false);\n"
                    for name in TABLES
                )
            )
            run([duckdb, "-no-agent", "-batch", "-bail"], sql)
            for name in TABLES:
                node.pg(f"\\copy {name} FROM '{directory / (name + '.csv')}' WITH (FORMAT csv)")
        node.pg("ANALYZE; BEGIN;\n" + "".join(
            f"SELECT prism.create_mirror('{name}');\n" for name in TABLES
        ) + "COMMIT;")
        wait_for(lambda: node.pg("SELECT count(*) FROM prism.status WHERE state='ready';"),
                 str(len(TABLES)), timeout=60)
        print(f"TPC-H SF 0.01, lineitem={node.pg('SELECT count(*) FROM lineitem;')}", flush=True)

        for file in files:
            sql = file.read_text()
            native = node.pg(SHOW_NULL + sql)
            try:
                required_sql = REMOTE_AVERAGE if file.stem in {"q17", "q22"} else None
                actual = mirror_result(node, sql, required_sql, show_null=True)
                assert actual == native, f"PG={native[:420]!r}, Prism={actual[:420]!r}"
                status = f"mirror, matches PostgreSQL, {len(native.splitlines())} rows"
            except (RuntimeError, AssertionError) as error:
                status = str(error)
                reports.append((file.stem, status))
            print(f"{file.stem.upper()} {status}", flush=True)
        check_expression_boundaries(node)
        check_predicate_averages(node)
        check_q17_with_sales(node, (queries / "q17.sql").read_text())
    finally:
        node.stop()
    return reports


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--duckdb", required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--upstream", required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--tpch-extension", type=lambda value: Path(value).resolve())
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-tpch-", dir="/tmp") as directory:
        failures = check_tpch(Node(args.pg_bin, None, Path(directory)),
                              args.duckdb, args.tpch_extension, args.upstream)
    if failures:
        raise SystemExit(f"{len(failures)} TPC-H queries did not meet the expected route or result")
