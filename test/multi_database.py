#!/usr/bin/env python3
"""Verify independent workers and mirror routes within one PostgreSQL instance."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import re
import signal
import subprocess
import tempfile

from recovery import Node
from smoke import config_path, wait_for


def check_partial_wal_tail(node, database, worker_pid):
    psql = [node.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *node.connection, "-d", database]
    with subprocess.Popen(psql, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as writer:
        os.kill(worker_pid, signal.SIGSTOP)
        try:
            committed = node.pg(
                "UPDATE orders SET amount=amount+1 WHERE id=1; SELECT pg_current_wal_flush_lsn();",
                database,
            )
            # Keep the writer transaction open so only full WAL pages flush.
            writer.stdin.write(
                "BEGIN; SELECT pg_logical_emit_message(true, 'prism-test', repeat('x', 65536), false);\n"
            )
            writer.stdin.flush()
            record_end = writer.stdout.readline().strip()
            assert record_end, "the test transaction did not write a WAL record"
            wait_for(lambda: node.pg(
                f"SELECT pg_current_wal_flush_lsn() > '{committed}'::pg_lsn "
                f"AND pg_current_wal_flush_lsn() < '{record_end}'::pg_lsn;",
                database,
            ), "t", timeout=10)
        finally:
            os.kill(worker_pid, signal.SIGCONT)

        result = node.pg(
            f"SELECT prism.wait_until_applied('{committed}', 3000); "
            "SELECT applied_lsn, decoded_lsn, source_wal_lsn, pg_current_wal_flush_lsn() "
            "FROM prism.status WHERE source='orders'::regclass;",
            database,
        ).splitlines()
        assert result[0] == "t", f"CDC did not apply {committed} with WAL ending inside {record_end}: {result}"
        writer.communicate("ROLLBACK;\n", timeout=15)


def multi_database_test(node):
    first = "postgres"
    second = "Reporting East"
    databases = (first, second)
    query = ("SELECT sum(o.amount) FROM orders AS o "
             "JOIN customers AS c ON c.id=o.customer_id WHERE c.active;")

    def wait_ready(database, generation):
        wait_for(lambda: node.pg(
            "SELECT count(*) FROM prism.status "
            f"WHERE state='ready' AND sync_state='caught_up' AND rebuild_generation={generation} "
            "AND NOT rebuild_pending;", database
        ), "2", timeout=30)

    def routed_total(database, expected):
        assert node.pg("SET prism.require_mirror=on; " + query, database) == str(expected)

    def apply(database, change):
        lsn = node.pg("BEGIN; " + change + " COMMIT; SELECT pg_current_wal_flush_lsn();", database)
        applied = node.pg(f"SELECT prism.wait_until_applied('{lsn}', 10000);", database)
        if applied != "t":
            status = node.pg(
                "SELECT s.state, s.applied_lsn, s.decoded_lsn, s.source_wal_lsn, pg_current_wal_flush_lsn(), "
                "a.wait_event_type, a.wait_event "
                "FROM prism.status s LEFT JOIN pg_stat_activity a ON a.pid = s.worker_pid "
                "WHERE s.source = 'orders'::regclass;",
                database,
            )
            raise AssertionError(f"{database}: CDC did not reach {lsn}; worker status: {status}")

    def state(database):
        return node.pg(
            "SELECT worker_pid, state, slot_acquired FROM prism.node_status;", database
        )

    def thread_counts():
        matches = re.findall(r"pg_prism DuckDB threads for database (\d+): (\d+)", node.log.read_text())
        return {int(oid): int(count) for oid, count in matches}

    def mirror_ports(database):
        ports = node.pg(
            "SELECT substring(prism.reader_sql(tab) FROM 'quack:127[.]0[.]0[.]1:([0-9]+)') "
            "FROM (VALUES ('orders'::regclass), ('customers'::regclass)) AS r(tab);", database
        )
        return tuple(map(int, ports.splitlines()))

    try:
        node.initialize()
        config = node.data / "postgresql.conf"
        with config.open("a") as settings:
            settings.write(
                "prism.database = ''\n"
                "autovacuum = off\n"
                "wal_writer_delay = 10ms\n"
                "wal_writer_flush_after = 0\n"
            )
        node.start()
        node.pg("""
            CREATE EXTENSION pg_prism CASCADE;
            CREATE TABLE customers(id integer PRIMARY KEY, active boolean);
            CREATE TABLE orders(id bigint PRIMARY KEY, customer_id integer, amount bigint);
            INSERT INTO customers VALUES (1,true), (2,false);
            INSERT INTO orders VALUES (1,1,10), (2,1,20), (3,2,100);
        """)
        # A clone starts with the same relation OIDs and the same table names.
        node.pg('CREATE DATABASE "Reporting East" TEMPLATE postgres;')
        node.pg("UPDATE orders SET amount=amount*10;", second)
        oid_query = "SELECT 'orders'::regclass::oid, 'customers'::regclass::oid;"
        assert node.pg(oid_query, first) == node.pg(oid_query, second)
        node.pg('ALTER DATABASE "Reporting East" ALLOW_CONNECTIONS false;')
        node.stop()
        with config.open("a") as settings:
            settings.write("prism.databases = " + config_path('postgres, "Reporting East"') + "\n")
        node.start()
        assert node.pg("SHOW prism.quack_port;") == "0"
        assert node.pg("SHOW prism.duckdb_threads;") == "0"

        for database in databases:
            if database == second:
                assert node.pg("SELECT count(*) FROM pg_stat_activity "
                               "WHERE datname='Reporting East' AND backend_type='pg_prism mirror';") == "0"
                node.pg('ALTER DATABASE "Reporting East" ALLOW_CONNECTIONS true;')
            node.pg("SELECT prism.create_mirror('orders'), prism.create_mirror('customers');", database)
            wait_ready(database, 0)

        worker_states = {database: state(database) for database in databases}
        assert all(value.endswith("|ready|t") for value in worker_states.values()), worker_states
        assert len(set(worker_states.values())) == 2, worker_states
        slots = node.pg("SELECT database, slot_name FROM pg_replication_slots "
                        "WHERE plugin='pg_prism' AND active AND NOT temporary ORDER BY database;")
        assert set(line.split("|")[0] for line in slots.splitlines()) == set(databases), slots
        assert len(list(node.mirrors.glob("prism_*.duckdb"))) == 2

        endpoints = {}
        for database, expected in zip(databases, (30, 300)):
            routed_total(database, expected)
            plan = node.pg("SET prism.require_mirror=on; EXPLAIN (ANALYZE, COSTS OFF) " + query, database)
            assert "PrismMirrorScan" in plan and "HASH_JOIN" in plan
            orders_port, customers_port = mirror_ports(database)
            assert 1 <= orders_port == customers_port <= 65535, (orders_port, customers_port)
            endpoints[database] = orders_port
            assert node.pg("SELECT database_name FROM prism.disk_usage WHERE total_bytes>0;", database) == database
            assert node.pg("SELECT count(checkpointed_data_bytes) FROM prism.table_disk_usage;", database) == "2"
        assert len(set(endpoints.values())) == 2

        database_oids = {int(node.pg("SELECT oid FROM pg_database WHERE datname=current_database();", database))
                         for database in databases}
        automatic_threads = thread_counts()
        assert set(automatic_threads) == database_oids and min(automatic_threads.values()) >= 1
        for threads in (1, 6):
            node.pg(f"ALTER SYSTEM SET prism.duckdb_threads = {threads}; SELECT pg_reload_conf();")
            wait_for(thread_counts, dict.fromkeys(database_oids, threads), timeout=30)
            for database, expected in zip(databases, (30, 300)):
                assert state(database) == worker_states[database]
                assert mirror_ports(database) == (endpoints[database], endpoints[database])
                routed_total(database, expected)

        with ThreadPoolExecutor(max_workers=2) as pool:
            changed_first = pool.submit(apply, first, """
                UPDATE orders SET amount=15 WHERE id=1;
                DELETE FROM orders WHERE id=2;
                INSERT INTO orders VALUES (4,1,40);
            """)
            changed_second = pool.submit(apply, second, """
                UPDATE orders SET amount=250 WHERE id=2;
                DELETE FROM orders WHERE id=1;
                INSERT INTO orders VALUES (5,1,500);
            """)
            changed_first.result()
            changed_second.result()
        routed_total(first, 55)
        routed_total(second, 750)
        node.pg("ALTER SYSTEM RESET prism.duckdb_threads; SELECT pg_reload_conf();")
        wait_for(thread_counts, automatic_threads, timeout=30)

        worker_pid = int(worker_states[first].split("|")[0])
        psql = [node.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *node.connection, "-d", first]
        with subprocess.Popen(psql, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as blocker:
            try:
                blocker.stdin.write("BEGIN; LOCK TABLE orders IN ACCESS EXCLUSIVE MODE; SELECT 'locked';\n")
                blocker.stdin.flush()
                assert blocker.stdout.readline().strip() == "locked"
                assert node.pg("SELECT prism.rebuild_mirrors();", first) == "1"
                wait_for(lambda: node.pg(
                    f"SELECT wait_event_type FROM pg_stat_activity WHERE pid={worker_pid};"
                ), "Lock")
                apply(second, "UPDATE orders SET amount=570 WHERE id=5;")
                routed_total(second, 820)
                wait_ready(second, 0)
                assert state(second) == worker_states[second]
            finally:
                blocker.communicate("COMMIT;\n", timeout=15)

        wait_ready(first, 1)
        routed_total(first, 55)
        node.pg("SELECT prism.rebuild_mirror('orders');", second)
        wait_ready(second, 0)
        routed_total(second, 820)
        assert all(state(database) == worker_states[database] for database in databases)

        with subprocess.Popen([*psql[:-1], second], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              text=True) as reader:
            try:
                reader.stdin.write("SET prism.require_mirror=on; SET plan_cache_mode=force_generic_plan;"
                                   "SELECT pg_backend_pid(); PREPARE report AS " + query + " EXECUTE report;\n")
                reader.stdin.flush()
                reader_pid = reader.stdout.readline().strip()
                assert reader_pid.isdecimal() and reader.stdout.readline().strip() == "820"

                second_pid = int(worker_states[second].split("|")[0])
                assert node.pg(f"SELECT pg_terminate_backend({second_pid}, 5000);") == "t"
                wait_ready(second, 0)
                assert state(second) != worker_states[second]

                reader.stdin.write("SELECT pg_backend_pid(); EXECUTE report;\n")
                reader.stdin.flush()
                assert reader.stdout.readline().strip() == reader_pid
                assert reader.stdout.readline().strip() == "820"
            finally:
                reader.communicate(timeout=15)

        assert state(first) == worker_states[first]
        routed_total(first, 55)
        routed_total(second, 820)

        resumes = node.log.read_text().count("pg_prism resumed mirror from")
        node.stop()
        node.start()
        wait_ready(first, 1)
        wait_ready(second, 0)
        routed_total(first, 55)
        routed_total(second, 820)
        assert node.pg("SELECT database, slot_name FROM pg_replication_slots "
                       "WHERE plugin='pg_prism' AND active AND NOT temporary ORDER BY database;") == slots
        assert node.log.read_text().count("pg_prism resumed mirror from") == resumes + 2
        print("CDC and routed totals after restart: postgres=55, Reporting East=820")

        wait_ready(first, 1)
        check_partial_wal_tail(node, first, int(state(first).split("|")[0]))
        routed_total(first, 56)
        routed_total(second, 820)
        print("PASS: a partially flushed WAL record does not hold back an earlier commit")
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-40:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-databases-", dir="/tmp") as directory:
        node = Node(args.pg_bin.resolve(), None, Path(directory).resolve())
        multi_database_test(node)
    print("PASS: two databases with identical source OIDs, independent CDC, routing, rebuilds and thread reload")
