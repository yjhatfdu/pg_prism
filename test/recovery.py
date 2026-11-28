#!/usr/bin/env python3
"""Verify portable registrations, restore rebuilds and hot-standby CDC."""

import argparse
from pathlib import Path
import tempfile

from smoke import config_path, run, wait_for


class Node:
    def __init__(self, bindir, extensions, root):
        self.bindir = bindir
        self.pg_major = int(run([bindir / "pg_config", "--version"]).stdout.split()[1].split(".")[0])
        self.data = root / "data"
        self.sockets = root / "socket"
        self.mirrors = root / "mirrors"
        self.log = root / "postgres.log"
        self.sockets.mkdir(parents=True, mode=0o700)
        self.mirrors.mkdir(mode=0o700)
        self.extensions = extensions
        self.pg_ctl = [bindir / "pg_ctl", "-D", self.data, "-w"]
        self.connection = ["-h", self.sockets, "-p", "5432", "-U", "prism_test"]

    def initialize(self):
        run([self.bindir / "initdb", "-D", self.data, "-U", "prism_test", "-A", "trust",
             "--no-locale", "-E", "UTF8"])
        self.configure()

    def configure(self):
        with (self.data / "postgresql.conf").open("a") as config:
            config.write(
                "\nlisten_addresses = ''\n"
                "port = 5432\n"
                f"unix_socket_directories = {config_path(self.sockets)}\n"
                "wal_level = logical\n"
                "hot_standby_feedback = on\n"
                "shared_preload_libraries = 'pg_duckdb,pg_prism'\n"
                "prism.database = 'postgres'\n"
                f"prism.directory = {config_path(self.mirrors)}\n"
                "prism.poll_ms = 30\n"
            )
            if self.pg_major >= 19:
                config.write("output_plugin_libraries = 'pgoutput,test_decoding,pg_prism'\n")
            if self.extensions:
                config.write(
                    f"prism.extension_directory = {config_path(self.extensions)}\n"
                    f"duckdb.extension_directory = {config_path(self.extensions)}\n"
                )

    def start(self):
        run(self.pg_ctl + ["-l", self.log, "start"])

    def stop(self):
        if (self.data / "postmaster.pid").exists():
            run(self.pg_ctl + ["-m", "fast", "stop"])

    def pg(self, sql, database="postgres"):
        args = [self.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *self.connection, "-d", database]
        return run(args, sql).stdout.strip()

    def read_mirror(self, projection="r['id'], r['amount']"):
        return self.pg(
            "SELECT duckdb.load_extension('quack');\n"
            "SELECT prism.reader_sql() AS mirror_sql \\gset\n"
            f"SELECT {projection} FROM duckdb.query(:'mirror_sql') AS r;"
        )

    def quack_port(self, database="postgres"):
        return int(self.pg(
            "SELECT substring(prism.reader_sql() FROM 'quack:127[.]0[.]0[.]1:([0-9]+)');", database
        ))


def recovery_test(bindir, extensions, root):
    primary, restored, standby = (
        Node(bindir, extensions, root / name)
        for name in ("primary", "restored", "standby")
    )
    try:
        primary.initialize()
        primary.start()
        primary.pg(
            'CREATE EXTENSION pg_prism CASCADE;'
            'CREATE SCHEMA "Sales Data";'
            'CREATE TABLE "Sales Data"."Order Items"(id bigint PRIMARY KEY, amount bigint);'
            'INSERT INTO "Sales Data"."Order Items" VALUES (1,10),(2,20);'
            'SELECT prism.create_mirror(\'"Sales Data"."Order Items"\');'
            'ALTER TABLE "Sales Data"."Order Items" RENAME TO "Restorable Orders";'
        )
        wait_for(lambda: primary.pg("SELECT state FROM prism.status;"), "ready")
        initial_oid = primary.pg("SELECT source_oid::oid FROM prism.mirrors;")
        dump = root / "registered.dump"
        run([bindir / "pg_dump", "-Fc", *primary.connection, "-d", "postgres", "-f", dump])

        restored.initialize()
        restored.start()
        restored.pg("CREATE SCHEMA oid_offset; " + "".join(
            f"CREATE TABLE oid_offset.t_{i}(id integer);" for i in range(32)
        ))
        run([bindir / "pg_restore", "--exit-on-error", "--no-owner",
             *restored.connection, "-d", "postgres", dump])
        restored_oid = restored.pg("SELECT source_oid::oid FROM prism.mirrors;")
        assert restored_oid and restored_oid != initial_oid
        assert restored.pg(
            'SELECT source_oid = \'"Sales Data"."Restorable Orders"\'::regclass FROM prism.mirrors;'
        ) == "t"
        generation = int(restored.pg("SELECT prism.rebuild_mirrors();"))
        wait_for(lambda: restored.pg(
            "SELECT state='ready' AND sync_state='caught_up' AND "
            f"rebuild_generation={generation} FROM prism.status;"
        ), "t")
        assert restored.read_mirror() == "1|10\n2|20"
        assert restored.pg("SELECT snapshot_rows, snapshot_complete, node_role FROM prism.status;") == "2|t|primary"

        run([bindir / "pg_basebackup", *primary.connection, "-D", standby.data,
             "-Xs", "-R", "-C", "-S", "prism_physical", "-c", "fast"], timeout=60)
        standby.configure()
        standby.start()

        def standby_status():
            # A quiet primary may not have emitted another running-xacts record yet.
            primary.pg("SELECT pg_log_standby_snapshot();")
            return standby.pg("SELECT state, node_role FROM prism.status;")

        wait_for(standby_status, "ready|standby", timeout=30)
        assert len({primary.quack_port(), restored.quack_port(), standby.quack_port()}) == 3
        assert standby.pg("SELECT source_oid::oid FROM prism.mirrors;") == initial_oid
        assert standby.read_mirror() == "1|10\n2|20"
        assert standby.pg("SELECT snapshot_rows, snapshot_complete FROM prism.status;") == "2|t"
        worker = standby.pg("SELECT worker_pid FROM prism.status;")
        primary.pg(
            'BEGIN; UPDATE "Sales Data"."Restorable Orders" SET amount=11 WHERE id=1;'
            'DELETE FROM "Sales Data"."Restorable Orders" WHERE id=2;'
            'INSERT INTO "Sales Data"."Restorable Orders" VALUES (3,30); COMMIT;'
        )
        wait_for(standby.read_mirror, "1|11\n3|30")

        lsn = primary.pg(
            'ALTER TABLE "Sales Data"."Restorable Orders" ADD COLUMN memo text DEFAULT \'standby\';'
            'UPDATE "Sales Data"."Restorable Orders" SET memo=\'changed\' WHERE id=3;'
            'SELECT pg_current_wal_flush_lsn();'
        )
        wait_for(lambda: standby.pg(
            f"SELECT COALESCE(state='ready' AND applied_lsn >= '{lsn}',false) FROM prism.status;"
        ), "t")
        mirrored = standby.read_mirror("r['id'], r['memo']")
        assert mirrored == "1|standby\n3|changed", (
            mirrored,
            standby.pg('SELECT id,memo FROM "Sales Data"."Restorable Orders" ORDER BY id;'),
            standby.pg("SELECT * FROM prism.status;"),
        )
        assert standby.pg("SELECT worker_pid FROM prism.status;") == worker

        standby.stop()
        standby.start()
        wait_for(lambda: standby.pg("SELECT state, node_role FROM prism.status;"), "ready|standby")
        assert "pg_prism resumed mirror from" in standby.log.read_text()
        assert standby.read_mirror("r['id'], r['memo']") == "1|standby\n3|changed"
        worker = standby.pg("SELECT worker_pid FROM prism.status;")
        reader = standby.pg("SELECT prism.reader_sql();")

        primary.pg('INSERT INTO "Sales Data"."Restorable Orders" VALUES (7,70);')
        wait_for(primary.read_mirror, "1|11\n3|30\n7|70")
        wait_for(standby.read_mirror, "1|11\n3|30\n7|70")
        primary_before_resume = primary.pg("SELECT worker_pid, snapshot_rows, rebuild_generation FROM prism.status;")
        assert primary_before_resume.endswith("|2|0")

        def standby_cap(setting):
            with (standby.data / "postgresql.conf").open("a") as config:
                config.write(f"\nprism.max_slot_wal_keep_size = '{setting}'\n")
            run(standby.pg_ctl + ["reload"])
            wait_for(lambda: standby.pg("SHOW prism.max_slot_wal_keep_size;"), setting)

        standby_cap("0")
        primary.pg("SELECT pg_log_standby_snapshot();")
        wait_for(lambda: standby.pg(
            "SELECT state, reason, paused_wal_bytes > wal_limit_bytes, slot_acquired FROM prism.node_status;"
        ), "paused|wal_limit_exceeded|t|f")
        wait_for(lambda: standby.pg("SELECT count(*) FROM pg_replication_slots WHERE plugin='pg_prism';"), "0")
        standby_cap("10GB")
        assert standby.pg("SHOW transaction_read_only;") == "on"
        standby.pg("SELECT prism.resume_mirrors();")
        wait_for(standby_status, "ready|standby", timeout=30)
        assert standby.read_mirror() == "1|11\n3|30\n7|70"
        assert standby.pg("SELECT snapshot_rows FROM prism.status;") == "3"
        assert standby.pg("SELECT resume_pending, paused_wal_bytes IS NULL FROM prism.node_status;") == "f|t"
        assert primary.pg("SELECT worker_pid, snapshot_rows, rebuild_generation FROM prism.status;") == primary_before_resume
        assert primary.read_mirror() == "1|11\n3|30\n7|70"

        assert standby.pg("SELECT worker_pid FROM prism.status;") == worker
        assert standby.pg("SELECT prism.reader_sql();") == reader

        primary.stop()
        run(standby.pg_ctl + ["promote"])
        wait_for(lambda: standby.pg("SELECT state, node_role FROM prism.status;"), "ready|primary")
        assert standby.pg("SELECT worker_pid FROM prism.status;") == worker
        assert standby.pg("SELECT prism.reader_sql();") == reader
        standby.pg('INSERT INTO "Sales Data"."Restorable Orders" VALUES (4,40);')
        wait_for(standby.read_mirror, "1|11\n3|30\n4|40\n7|70")
    except Exception:
        for node in (primary, restored, standby):
            if node.log.exists():
                print(f"{node.log.parent.name}\n" + "\n".join(node.log.read_text().splitlines()[-20:]))
        raise
    finally:
        for node in (standby, restored, primary):
            node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    parser.add_argument("--duckdb-extension-dir", type=Path, required=True)
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-recovery-", dir="/tmp") as directory:
        recovery_test(options.pg_bin.resolve(), options.duckdb_extension_dir.resolve(), Path(directory).resolve())
    print("PASS: dump/restore, standby CDC and restart, standby-only recovery after WAL pause, and promotion")
