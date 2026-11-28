#!/usr/bin/env python3
"""Exercise SQL-only database activation and the version-specific WAL setup."""

import argparse
from pathlib import Path
import tempfile

from recovery import Node
from smoke import config_path, run, wait_for


class SqlActivationNode(Node):
    def configure(self):
        with (self.data / "postgresql.conf").open("a") as settings:
            settings.write(
                "\nlisten_addresses = ''\n"
                f"unix_socket_directories = {config_path(self.sockets)}\n"
                "shared_preload_libraries = 'pg_duckdb,pg_prism'\n"
            )
            if self.pg_major < 19:
                settings.write("wal_level = logical\n")


def create_orders(node, database, amount):
    node.pg("CREATE EXTENSION pg_prism CASCADE;"
            "CREATE TABLE orders(id bigint PRIMARY KEY, amount bigint);"
            f"INSERT INTO orders VALUES (1,{amount});", database)


def sql_activation_test(node):
    def check_output_plugins():
        assert node.pg(
            "SELECT NOT EXISTS (SELECT FROM pg_settings WHERE name='output_plugin_libraries' "
            "AND setting LIKE '%pg_prism%');"
        ) == "t"

    def ready(database):
        wait_for(lambda: node.pg("SELECT state FROM prism.status;", database), "ready", timeout=30)

    def total(database, expected):
        assert node.pg("SET prism.require_mirror=on; SELECT sum(amount) FROM orders;", database) == str(expected)

    def slot_count(expected):
        wait_for(lambda: node.pg(
            "SELECT count(*) FROM pg_replication_slots WHERE plugin='pg_prism' AND NOT temporary;"
        ), str(expected), timeout=30)

    try:
        node.initialize()
        node.start()
        started_at = node.pg("SELECT pg_postmaster_start_time();")
        if node.pg_major >= 19:
            assert node.pg("SHOW wal_level; SHOW effective_wal_level;") == "replica\nreplica"
        else:
            assert node.pg("SHOW wal_level;") == "logical"
        check_output_plugins()
        assert node.pg("SHOW prism.database; SHOW prism.databases;") == ""
        mirror_directory = Path(str(node.data) + ".pg_prism")
        create_orders(node, "postgres", 10)
        node.pg("INSERT INTO prism.mirrors (source_oid) SELECT 'orders'::regclass WHERE false;")
        node.pg("BEGIN; SELECT prism.create_mirror('orders'); ROLLBACK;")
        assert node.pg("""
            SELECT count(*) FROM pg_shseclabel WHERE provider='pg_prism';
        """) == "0"
        assert node.pg("SELECT state FROM prism.status;") == "stopped"
        assert not mirror_directory.exists()

        node.pg("SELECT prism.create_mirror('orders');")
        ready("postgres")
        first_port = node.quack_port("postgres")
        first_pid = node.pg("SELECT worker_pid FROM prism.node_status;")
        if node.pg_major >= 19:
            assert node.pg("SHOW effective_wal_level;") == "logical"
        check_output_plugins()
        total("postgres", 10)
        slot_count(1)

        node.pg('CREATE DATABASE "Reporting East";')
        create_orders(node, "Reporting East", 100)
        assert node.pg("SELECT state FROM prism.status;", "Reporting East") == "stopped"
        node.pg("SELECT prism.create_mirror('orders');", "Reporting East")
        ready("Reporting East")
        assert node.quack_port("Reporting East") != first_port
        assert node.pg("SELECT pg_postmaster_start_time();", "Reporting East") == started_at
        assert node.pg("SELECT worker_pid FROM prism.node_status;") == first_pid
        assert len(list(mirror_directory.glob("prism_*.duckdb"))) == 2
        slot_count(2)
        lsn = node.pg("UPDATE orders SET amount=amount+23; SELECT pg_current_wal_flush_lsn();", "Reporting East")
        assert node.pg(f"SELECT prism.wait_until_applied('{lsn}', 10000);", "Reporting East") == "t"
        total("Reporting East", 123)
        total("postgres", 10)
        print("PASS: two SQL-activated databases share a postmaster and use independent Quack ports and CDC")

        node.stop()
        node.start()
        ready("postgres")
        ready("Reporting East")
        assert node.log.read_text().count("pg_prism resumed mirror from") == 2
        total("postgres", 10)
        total("Reporting East", 123)

        dump = node.data.parent / "registry.dump"
        run([node.bindir / "pg_dump", "-Fc", *node.connection, "-d", "Reporting East", "-f", dump])
        node.pg("CREATE DATABASE restored;")
        run([node.bindir / "pg_restore", "--exit-on-error", "--no-owner",
             *node.connection, "-d", "restored", dump])
        ready("restored")
        slot_count(3)
        total("restored", 123)

        node.pg("DROP EXTENSION pg_prism;", "Reporting East")
        slot_count(2)
        wait_for(lambda: node.pg(
            "SELECT count(*) FROM pg_stat_activity "
            "WHERE datname='Reporting East' AND backend_type='pg_prism mirror';"
        ), "0")
        assert node.pg("""
            SELECT count(*) FROM pg_shseclabel
            WHERE objoid = (SELECT oid FROM pg_database WHERE datname='Reporting East')
              AND provider='pg_prism';
        """) == "0"
        total("postgres", 10)
        total("restored", 123)
        print("PASS: startup and dump/restore rediscover registrations, and DROP EXTENSION releases its worker and slot")
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-45:]))
        raise
    finally:
        node.stop()


def standby_activation_test(primary, standby):
    def wait_mirror(database):
        def state():
            primary.pg("SELECT pg_log_standby_snapshot();")
            return standby.pg("SELECT state,node_role FROM prism.status;", database)

        wait_for(state, "ready|standby", timeout=30)

    try:
        primary.initialize()
        primary.start()
        create_orders(primary, "postgres", 10)
        primary.pg("SELECT prism.create_mirror('orders');")
        wait_for(lambda: primary.pg("SELECT state FROM prism.status;"), "ready", timeout=30)
        run([primary.bindir / "pg_basebackup", *primary.connection, "-D", standby.data, "-Xs", "-R",
             "-C", "-S", "prism_physical", "-c", "fast"], timeout=60)
        assert not list(standby.data.rglob("*.duckdb"))
        standby.configure()
        with (standby.data / "postgresql.conf").open("a") as settings:
            settings.write("hot_standby_feedback = on\n")
        standby.start()
        wait_mirror("postgres")
        started_at = standby.pg("SELECT pg_postmaster_start_time();")
        first_pid = standby.pg("SELECT worker_pid FROM prism.node_status;")

        primary.pg("CREATE DATABASE prism_later;")
        create_orders(primary, "prism_later", 100)
        lsn = primary.pg("SELECT prism.create_mirror('orders'); SELECT pg_current_wal_flush_lsn();",
                         "prism_later").splitlines()[-1]
        wait_for(lambda: standby.pg(f"SELECT pg_last_wal_replay_lsn() >= '{lsn}';"), "t")
        wait_mirror("prism_later")
        assert standby.pg("SELECT pg_postmaster_start_time();", "prism_later") == started_at
        assert standby.pg("SELECT worker_pid FROM prism.node_status;") == first_pid
        assert standby.pg("SELECT count(*) FROM pg_replication_slots WHERE plugin='pg_prism' AND active;") == "2"
        lsn = primary.pg("UPDATE orders SET amount=107; SELECT pg_current_wal_flush_lsn();", "prism_later")
        assert standby.pg(f"SELECT prism.wait_until_applied('{lsn}', 15000);", "prism_later") == "t"
        query = "SET prism.require_mirror=on; SELECT sum(amount) FROM orders;"
        assert standby.pg(query, "prism_later") == "107"
        assert standby.pg(query, "postgres") == "10"
        print("PASS: hot standby discovers a new database from WAL replay and routes its CDC without a restart")
    except Exception:
        for node in (primary, standby):
            if node.log.exists():
                print("\n".join(node.log.read_text().splitlines()[-30:]))
        raise
    finally:
        standby.stop()
        primary.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-sql-activation-", dir="/tmp") as directory:
        root = Path(directory).resolve()
        bindir = args.pg_bin.resolve()
        sql_activation_test(SqlActivationNode(bindir, None, root / "sql"))
        standby_activation_test(SqlActivationNode(bindir, None, root / "source"),
                                SqlActivationNode(bindir, None, root / "standby"))
