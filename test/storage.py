#!/usr/bin/env python3
"""Check file and checkpointed table usage, including database isolation."""

import argparse
from pathlib import Path
import tempfile

from recovery import Node
from smoke import free_port, run, wait_for


def storage_test(node):
    def wait_ready():
        wait_for(lambda: node.pg(
            "SELECT count(*) FROM prism.status WHERE state='ready' AND sync_state='caught_up';"
        ), "2")

    def check_file_usage(mirror):
        name, database, wal, temp, total, allocated = node.pg(
            "SELECT * FROM prism.disk_usage;"
        ).split("|")
        wal_paths = [Path(str(mirror) + suffix) for suffix in (".wal", ".wal.checkpoint", ".wal.recovery")]
        temp_paths = list(Path(str(mirror) + ".tmp").glob("*"))
        files = [path.stat() for path in [mirror, *wal_paths, *temp_paths] if path.is_file()]
        assert name == "postgres"
        assert int(database) == mirror.stat().st_size
        assert int(wal) == sum(path.stat().st_size for path in wal_paths if path.is_file())
        assert int(temp) == sum(path.stat().st_size for path in temp_paths if path.is_file())
        assert int(total) == sum(file.st_size for file in files)
        assert int(allocated) == sum(file.st_blocks * 512 for file in files)
        return name, database, wal, temp, total, allocated

    try:
        node.initialize()
        node.start()
        node.pg("""
            CREATE EXTENSION pg_prism VERSION '0.1.6' CASCADE;
            CREATE TABLE orders(id bigint PRIMARY KEY, payload text);
            CREATE TABLE empty_orders(id bigint PRIMARY KEY);
            INSERT INTO orders SELECT i, repeat(md5(i::text), 96) FROM generate_series(1, 2048) AS s(i);
            SELECT prism.create_mirror('orders'), prism.create_mirror('empty_orders');
        """)
        wait_ready()
        node.pg("ALTER EXTENSION pg_prism UPDATE TO '0.1.7';")
        assert node.pg("SELECT extversion FROM pg_extension WHERE extname='pg_prism';") == "0.1.7"
        mirror, = node.mirrors.glob("prism_*.duckdb")
        before_restart = check_file_usage(mirror)
        spill_dir = Path(str(mirror) + ".tmp")
        spill_dir.mkdir(exist_ok=True)
        spill = spill_dir / "storage-test.block"
        try:
            with spill.open("wb") as file:
                file.seek(1024 * 1024)
                file.write(b"\0")
            assert int(check_file_usage(mirror)[3]) >= spill.stat().st_size
        finally:
            spill.unlink()

        # A normal shutdown checkpoints the DuckDB file.
        node.stop()
        node.start()
        wait_ready()
        after_restart = check_file_usage(mirror)
        stats = dict(row.split("|") for row in node.pg(
            "SET prism.require_mirror=on; SELECT * FROM prism.table_disk_usage;"
        ).splitlines())
        assert int(stats["orders"]) > 0 and stats["empty_orders"] == "0", stats

        node.pg("CREATE DATABASE prism_other; CREATE ROLE prism_observer;")
        node.pg("GRANT USAGE ON SCHEMA prism TO prism_observer;")
        args = [node.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *node.connection]
        for view in ("disk_usage", "table_disk_usage"):
            forbidden = run([*args, "-d", "postgres"],
                            f"SET ROLE prism_observer; SELECT * FROM prism.{view};", check=False)
            assert forbidden.returncode and "permission denied" in forbidden.stderr

        def other(sql, check=True):
            return run([*args, "-d", "prism_other"], sql, check=check)

        assert other("""
            CREATE EXTENSION pg_prism CASCADE;
            CREATE TABLE orders(id bigint PRIMARY KEY, payload text);
            INSERT INTO orders VALUES (1, 'other database');
            SET prism.enabled=on;
            SELECT payload FROM orders;
            SELECT state FROM prism.node_status;
            SELECT count(*) FROM prism.disk_usage;
            SELECT count(*) FROM prism.table_disk_usage;
        """).stdout.strip().splitlines() == ["other database", "stopped", "0", "0"]
        registration = other("SELECT prism.create_mirror('orders');", check=False)
        assert registration.returncode and "this database is not configured for pg_prism" in registration.stderr
        strict = other("SET prism.require_mirror=on; SELECT * FROM orders;", check=False)
        assert strict.returncode and "cannot execute the query on a mirror" in strict.stderr
        assert node.pg("""
            SELECT database FROM pg_replication_slots WHERE plugin='pg_prism';
        """) == "postgres"
        assert list(node.mirrors.glob("prism_*.duckdb")) == [mirror]
        print("DuckDB usage (database, main, WAL, temp, total, allocated):", before_restart, after_restart)
        print("Checkpointed table data (bytes):", stats)
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-storage-", dir="/tmp") as directory:
        storage_test(Node(args.pg_bin.resolve(), None, Path(directory).resolve(), free_port()))
    print("PASS: file usage, checkpointed data, privileges, upgrade and database isolation")
