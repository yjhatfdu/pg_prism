#!/usr/bin/env python3
"""Verify persistent CDC, three PostgreSQL shutdown modes and WAL retention."""

import argparse
from pathlib import Path
import tempfile

from recovery import Node
from smoke import free_port, run, wait_for


def durable_slot_test(node):
    def configure(settings):
        with (node.data / "postgresql.conf").open("a") as config:
            config.write(settings + "\n")

    def stop(mode):
        run(node.pg_ctl + ["-m", mode, "stop"])

    def caught_up(lsn):
        return node.pg("SELECT COALESCE(state='ready' AND applied_lsn >= "
                       f"'{lsn}', false) FROM prism.status;")

    def await_rows(rows, snapshot_rows):
        wait_for(lambda: node.pg("SELECT state FROM prism.status;"), "ready")
        wait_for(node.read_mirror, rows)
        assert node.pg("SELECT snapshot_rows FROM prism.status;") == str(snapshot_rows)

    def switch_wal(count):
        node.pg("".join(f"INSERT INTO wal_noise VALUES ({i}); SELECT pg_switch_wal();" for i in range(count)))

    try:
        run([node.bindir / "initdb", "-D", node.data, "-U", "prism_test", "-A", "trust",
             "--no-locale", "-E", "UTF8", "--wal-segsize=1"])
        node.configure()
        configure("min_wal_size = '4MB'\nmax_wal_size = '64MB'\n"
                  "prism.flush_at_wal_end = off\nprism.flush_ms = 10000\nprism.batch_rows = 2")
        node.start()
        assert node.pg("SHOW prism.max_slot_wal_keep_size;") == "10GB"
        node.pg("CREATE EXTENSION pg_prism CASCADE; CREATE TABLE sales(id bigint PRIMARY KEY, amount bigint); "
                "CREATE TABLE wal_noise(id bigint); INSERT INTO sales VALUES (1,10); SELECT prism.create_mirror('sales');")
        await_rows("1|10", 1)
        slot = node.pg("SELECT slot_name FROM pg_replication_slots WHERE plugin='pg_prism' AND NOT temporary;")
        assert slot.startswith("pg_prism_") and slot.count("_") == 2, slot

        lsn = node.pg("INSERT INTO sales VALUES (2,20),(3,30); SELECT pg_current_wal_flush_lsn();")
        wait_for(lambda: caught_up(lsn), "t")
        lsn = node.pg("UPDATE sales SET amount=40 WHERE id=2; SELECT pg_current_wal_flush_lsn();")
        wait_for(lambda: node.pg(f"SELECT decoded_lsn >= '{lsn}' AND applied_lsn < '{lsn}' FROM prism.status;"), "t")
        assert node.read_mirror() == "1|10\n2|20\n3|30"
        stop("fast")
        configure("prism.flush_at_wal_end = on")
        node.start()
        await_rows("1|10\n2|40\n3|30", 1)
        assert node.pg("SELECT slot_name FROM pg_replication_slots WHERE plugin='pg_prism' AND NOT temporary;") == slot
        print("PASS: fast stop discards the in-memory batch, then replays it from the persistent slot", flush=True)

        lsn = node.pg("UPDATE sales SET amount=50 WHERE id=2; SELECT pg_current_wal_flush_lsn();")
        wait_for(lambda: caught_up(lsn), "t")
        stop("immediate")
        node.start()
        await_rows("1|10\n2|50\n3|30", 1)
        stop("smart")
        node.start()
        await_rows("1|10\n2|50\n3|30", 1)
        assert node.log.read_text().count("pg_prism resumed mirror from") >= 3
        print("PASS: immediate crash recovery and smart shutdown retain the mirror", flush=True)

        node.pg("ALTER SYSTEM SET prism.max_slot_wal_keep_size = '1MB'; SELECT pg_reload_conf();")
        wait_for(lambda: node.pg("SHOW prism.max_slot_wal_keep_size;"), "1MB")
        switch_wal(4)
        wait_for(lambda: node.pg("SELECT state FROM prism.status;"), "paused")
        wait_for(lambda: node.pg("SELECT count(*) FROM pg_replication_slots WHERE plugin='pg_prism';"), "0")
        pause_detail = node.pg("SELECT reason, paused_wal_bytes FROM prism.node_status;")
        reason, paused_bytes = pause_detail.split("|")
        assert reason == "wal_limit_exceeded" and int(paused_bytes) > 1024 * 1024
        node.pg("INSERT INTO sales VALUES (4,60);")
        assert node.pg("SET prism.enabled=on; SELECT count(*) FROM sales;") == "4"
        stop("fast")
        node.start()
        wait_for(lambda: node.pg("SELECT state FROM prism.status;"), "paused")
        assert node.pg("SELECT count(*) FROM pg_replication_slots WHERE plugin='pg_prism';") == "0"
        assert node.pg("SELECT reason, paused_wal_bytes FROM prism.node_status;") == pause_detail
        node.pg("ALTER SYSTEM RESET prism.max_slot_wal_keep_size; SELECT pg_reload_conf();")
        wait_for(lambda: node.pg("SHOW prism.max_slot_wal_keep_size;"), "10GB")
        node.pg("SELECT prism.rebuild_mirrors();")
        await_rows("1|10\n2|50\n3|30\n4|60", 4)
        print("PASS: per-Prism WAL cap reload, durable pause, PG fallback and explicit resume", flush=True)

        stop("fast")
        configure("shared_preload_libraries = 'pg_duckdb'\nmax_slot_wal_keep_size = '2MB'")
        node.start()
        assert node.pg("SELECT active FROM pg_replication_slots WHERE plugin='pg_prism';") == "f"
        node.pg("INSERT INTO sales VALUES (5,70);")
        switch_wal(8)
        node.pg("CHECKPOINT; CHECKPOINT;")
        wait_for(lambda: node.pg("SELECT invalidation_reason FROM pg_replication_slots WHERE plugin='pg_prism';"),
                 "wal_removed")
        stop("fast")
        configure("shared_preload_libraries = 'pg_duckdb,pg_prism'\nmax_slot_wal_keep_size = -1")
        node.start()
        await_rows("1|10\n2|50\n3|30\n4|60\n5|70", 5)
        assert node.pg("SELECT slot_name FROM pg_replication_slots WHERE plugin='pg_prism' "
                       "AND invalidation_reason IS NULL;") == slot
        node.pg("SELECT prism.drop_mirror();")
        wait_for(lambda: node.pg("SELECT count(*) FROM pg_replication_slots WHERE plugin='pg_prism';"), "0")
        print("PASS: native WAL invalidation rebuilds the image, and the last deregistration drops the slot", flush=True)
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-48:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    parser.add_argument("--duckdb-extension-dir", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-durable-slot-", dir="/tmp") as directory:
        durable_slot_test(Node(args.pg_bin.resolve(), args.duckdb_extension_dir.resolve(),
                               Path(directory).resolve(), free_port()))
