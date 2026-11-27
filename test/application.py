#!/usr/bin/env python3
"""Exercise the SQL contract used by drivers and reporting roles."""

import argparse
from pathlib import Path
import tempfile

from recovery import Node
from smoke import free_port, wait_for


def application_test(node):
    analyst = "SET ROLE report_user; "
    prefer = analyst + "SET prism.enabled=on; "
    require = analyst + "SET prism.require_mirror=on; "
    explain = "EXPLAIN (ANALYZE, VERBOSE, COSTS OFF) "
    routed = "Execution: Shared DuckDB"
    native = "Execution: PostgreSQL Heap"

    def reject(sql, message):
        try:
            node.pg(sql)
        except RuntimeError as error:
            assert message in str(error), str(error)
        else:
            raise AssertionError("expected the statement to fail")

    try:
        node.initialize()
        node.start()
        node.pg("CREATE ROLE prism_analytics; CREATE ROLE report_user; GRANT prism_analytics TO report_user;")
        node.stop()
        with (node.data / "postgresql.conf").open("a") as settings:
            settings.write("\nduckdb.postgres_role='prism_analytics'\n"
                           "duckdb.autoinstall_known_extensions=off\n"
                           "prism.flush_at_wal_end=off\nprism.flush_ms=10000\nprism.batch_rows=2\n")
        node.start()
        node.pg("CREATE EXTENSION pg_prism CASCADE;")
        if node.extensions:
            node.pg("SELECT duckdb.install_extension('httpfs', 'https://extensions.duckdb.org');"
                    "SELECT duckdb.install_extension('quack', 'https://extensions.duckdb.org');")
        else:
            assert node.pg("SELECT count(*) FROM duckdb.extensions;") == "0"
            bundle = Path(node.pg("SHOW prism.extension_directory;"))
            assert all((bundle / f"{name}.duckdb_extension").is_file() for name in ("quack", "httpfs"))
        node.pg(r"""
            GRANT USAGE ON SCHEMA prism TO report_user;
            GRANT EXECUTE ON FUNCTION prism.wait_until_applied(pg_lsn, integer) TO report_user;
            CREATE TABLE orders(id bigint PRIMARY KEY, customer text, amount bigint,
                                customer_uuid uuid DEFAULT '00000000-0000-0000-0000-000000000001');
            CREATE TABLE raw_log(id bigint PRIMARY KEY);
            GRANT SELECT ON orders, raw_log TO report_user;
            INSERT INTO orders VALUES (1,$value$王'\reports$value$,10),(2,'bob',20),(3,'alice',30);
            SELECT prism.create_mirror('orders');
        """)
        wait_for(lambda: node.pg("SELECT state FROM prism.status;"), "ready")

        for mode in ("force_generic_plan", "force_custom_plan"):
            plan = node.pg(require + f"SET plan_cache_mode={mode}; " + r"""
                PREPARE report(bigint,text) AS
                    WITH selected AS (SELECT amount FROM orders WHERE id >= $1 AND customer=$2)
                    SELECT count(*), sum(amount) FROM selected;
                EXPLAIN (ANALYZE, VERBOSE, COSTS OFF) EXECUTE report(1,$value$王'\reports$value$);
                EXECUTE report(1,$value$王'\reports$value$);
                EXECUTE report(2,'bob');
                EXECUTE report(NULL,'bob');
            """)
            assert routed in plan, (mode, plan)
            assert "Mirror SQL:" not in plan
            assert plan.splitlines()[-3:] == ["1|10", "1|20", "0|"], plan

        bound = node.pg(require + """
            SELECT sum(amount) FROM orders WHERE id >= $1 AND customer = $2
            \\bind 1 bob
            \\g
        """)
        assert bound == "20", bound
        assert node.pg(require + """
            PREPARE customer_report(uuid) AS SELECT count(*) FROM orders WHERE customer_uuid=$1;
            EXECUTE customer_report('00000000-0000-0000-0000-000000000001');
            EXECUTE customer_report('00000000-0000-0000-0000-000000000002');
        """) == "3\n0"
        assert node.pg(require + "SELECT 42; SELECT current_database();") == "42\npostgres"
        reject(require + "SELECT count(*) FROM raw_log;", "no available mirror registration")
        reject(require + "BEGIN; SELECT count(*) FROM orders; COMMIT;", "cannot use a mirror")
        assert node.pg(prefer + "SELECT count(*) FROM raw_log;") == "0"

        floor = node.pg("INSERT INTO orders VALUES (4,'bob',40); SELECT pg_current_wal_insert_lsn();")
        assert node.pg(analyst + f"SELECT prism.wait_until_applied('{floor}', 25);") == "f"
        fresh = f"SET prism.min_lsn='{floor}'; SELECT sum(amount) FROM orders WHERE customer='bob';"
        assert node.pg(prefer + fresh) == "60"
        reject("\\set VERBOSITY verbose\n" + require + fresh, "55000")
        reject(require + fresh, "has not reached prism.min_lsn")
        fallback = node.pg(prefer + f"SET prism.min_lsn='{floor}'; " + explain + "SELECT count(*) FROM orders;")
        assert native in fallback and "prism.min_lsn" in fallback, fallback
        node.pg("INSERT INTO orders VALUES (5,'alice',50);")
        assert node.pg(analyst + f"SELECT prism.wait_until_applied('{floor}', 3000);") == "t"
        assert node.pg(require + fresh) == "60"
        assert routed in node.pg(require + f"SET prism.min_lsn='{floor}'; " + explain + "SELECT count(*) FROM orders;")
        reject(require + "SET prism.min_lsn='invalid';", "invalid value for parameter")

        require_cached = (analyst + "SET plan_cache_mode=force_generic_plan; "
                          "PREPARE from_heap AS SELECT count(*) FROM raw_log; EXECUTE from_heap; "
                          "SET prism.require_mirror=on; EXECUTE from_heap;")
        reject(require_cached, "no available mirror registration")
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-24:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    parser.add_argument("--duckdb-extension-dir", type=Path, help="override the installed Prism bundle")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-application-", dir="/tmp") as directory:
        extensions = args.duckdb_extension_dir.resolve() if args.duckdb_extension_dir else None
        application_test(Node(args.pg_bin.resolve(), extensions,
                              Path(directory).resolve(), free_port()))
    print("PASS: generic/custom and protocol bindings, strict routing, commit watermark, and normal fallback")
