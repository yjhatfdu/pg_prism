#!/usr/bin/env python3
"""Exercise registry growth, worker state and rebuild requests past 64 mirrors."""

import argparse
from pathlib import Path
import subprocess
import tempfile

from recovery import Node
from smoke import free_port, wait_for


def many_mirrors_test(node):
    def register(first, last):
        node.pg(f"""
            DO $block$
            BEGIN
                FOR i IN {first}..{last} LOOP
                    EXECUTE format('CREATE TABLE mirror_test.t_%s(id bigint PRIMARY KEY, amount bigint)', i);
                    EXECUTE format('INSERT INTO mirror_test.t_%s VALUES (1, $1)', i) USING i;
                    PERFORM prism.create_mirror(format('mirror_test.t_%s', i)::regclass);
                END LOOP;
            END;
            $block$;
        """)
        wait_for(lambda: node.pg("SELECT count(*) FROM prism.status WHERE state='ready';"), str(last), timeout=30)

    def total(expected):
        sql = ("SELECT sum(a.amount+b.amount) FROM mirror_test.t_1 AS a "
               "JOIN mirror_test.t_150 AS b USING (id);")
        assert node.pg("SET prism.require_mirror=on; " + sql) == str(expected)

    try:
        node.initialize()
        node.start()
        node.pg("CREATE EXTENSION pg_prism CASCADE; CREATE SCHEMA mirror_test;")
        register(1, 72)
        worker = node.pg("SELECT worker_pid FROM prism.node_status;")
        slot = node.pg("SELECT slot_name FROM pg_replication_slots WHERE plugin='pg_prism';")
        register(73, 150)
        total(151)

        psql = [node.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *node.connection, "-d", "postgres"]
        with subprocess.Popen(psql, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as blocker:
            try:
                blocker.stdin.write("BEGIN; LOCK TABLE mirror_test.t_1 IN ACCESS EXCLUSIVE MODE; SELECT 'locked';\n")
                blocker.stdin.flush()
                assert blocker.stdout.readline().strip() == "locked"
                wait_for(lambda: node.pg(
                    f"SELECT wait_event_type FROM pg_stat_activity WHERE pid={worker};"
                ), "Lock")
                node.pg("SELECT prism.rebuild_mirror(format('mirror_test.t_%s', i)::regclass) "
                        "FROM generate_series(2, 90) AS s(i);")
                assert node.pg("SELECT count(*) FROM prism.status WHERE rebuild_pending;") == "89"
            finally:
                blocker.communicate("COMMIT;\n", timeout=15)
        wait_for(lambda: node.pg(
            "SELECT count(*) FROM prism.status WHERE state='ready' AND NOT rebuild_pending;"
        ), "150", timeout=30)

        lsn = node.pg("DROP TABLE mirror_test.t_65; UPDATE mirror_test.t_150 SET amount=200; "
                      "SELECT pg_current_wal_flush_lsn();")
        wait_for(lambda: node.pg(
            "SELECT count(*) FROM prism.status WHERE state='ready' AND "
            f"applied_lsn >= '{lsn}';"
        ), "149", timeout=30)
        assert node.pg("SELECT count(*) FROM prism.status WHERE reason='source_dropped';") == "1"
        assert node.pg("SELECT worker_pid FROM prism.node_status;") == worker
        total(201)

        node.stop()
        node.start()
        wait_for(lambda: node.pg("SELECT count(*) FROM prism.status WHERE state='ready';"), "149", timeout=30)
        assert "pg_prism resumed mirror from" in node.log.read_text()
        assert node.pg("SELECT slot_name FROM pg_replication_slots WHERE plugin='pg_prism';") == slot
        assert node.pg("SELECT count(checkpointed_data_bytes), count(*) FROM prism.table_disk_usage;") == "149|150"
        total(201)
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-40:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    parser.add_argument("--duckdb-extension-dir", type=Path, help="override the installed Prism bundle")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-many-mirrors-", dir="/tmp") as directory:
        extensions = args.duckdb_extension_dir.resolve() if args.duckdb_extension_dir else None
        many_mirrors_test(Node(args.pg_bin.resolve(), extensions, Path(directory).resolve(), free_port()))
    print("PASS: 150 mirrors, 89 queued rebuilds, routed joins, CDC, drop, and persistent-slot restart")
