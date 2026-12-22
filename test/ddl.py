#!/usr/bin/env python3
"""Verify typed mirrors and single-table schema synchronization."""

import argparse
from pathlib import Path
import tempfile

from recovery import Node
from smoke import wait_for


def ddl_test(node):
    def read(source, columns):
        return node.pg(
            "SELECT duckdb.load_extension('quack');\n"
            f"SELECT prism.reader_sql('{source}'::regclass) AS mirror_sql \\gset\n"
            f"SELECT {columns} FROM duckdb.query(:'mirror_sql') AS r;"
        )

    def caught_up(source, lsn):
        return node.pg(
            "SELECT COALESCE(state = 'ready' AND "
            f"applied_lsn >= '{lsn}', false) FROM prism.status WHERE source = '{source}'::regclass;"
        )

    def apply(source, sql):
        lsn = node.pg(f"{sql}; SELECT pg_current_wal_flush_lsn();").splitlines()[-1]
        wait_for(lambda: caught_up(source, lsn), "t")
        return lsn

    def compare(query, lsn):
        heap = node.pg(query)
        for mode in ("enabled", "require_mirror"):
            actual = node.pg(f"SET prism.{mode}=on; SET prism.min_lsn='{lsn}'; " + query)
            assert actual == heap, (query, mode, actual, heap)

    try:
        node.initialize()
        node.start()
        node.pg(
            "CREATE EXTENSION pg_prism CASCADE;"
            "CREATE TABLE keep(id bigint PRIMARY KEY, amount bigint);"
            "INSERT INTO keep VALUES (1,10);"
            "SELECT prism.create_mirror('keep');"
        )
        wait_for(lambda: node.pg("SELECT state FROM prism.status;"), "ready")
        pid, slot = node.pg(
            "SELECT worker_pid,slot_name FROM prism.status,pg_replication_slots WHERE plugin='pg_prism';"
        ).split("|")
        reader = node.pg("SELECT prism.reader_sql('keep'::regclass);")
        apply("keep", "INSERT INTO keep VALUES (2,20)")

        apply(
            "inventory",
            'CREATE TABLE inventory("Note" text, sku smallint PRIMARY KEY, '
            'price numeric(12,2) NOT NULL, active boolean, stamp timestamp, '
            'batch uuid, received date, obsolete int);'
            "INSERT INTO inventory VALUES ('first',7,12.50,true,'2025-02-03 09:45',"
            "'12345678-1234-1234-1234-1234567890ab','2025-02-03',4);"
            "SELECT prism.create_mirror('inventory')",
        )
        initial = read("inventory", "r['sku'], r['Note'], r['price'], r['active']::boolean, r['batch'], r['received']")
        assert initial == "7|first|12.50|t|12345678-1234-1234-1234-1234567890ab|2025-02-03", initial
        assert node.pg("SELECT snapshot_rows FROM prism.status WHERE source='keep'::regclass;") == "1"

        apply(
            "inventory",
            """
            BEGIN;
            ALTER TABLE inventory RENAME COLUMN "Note" TO "Comment";
            ALTER TABLE inventory ALTER COLUMN price TYPE numeric(14,3) USING price * 2;
            ALTER TABLE inventory DROP COLUMN obsolete, ADD COLUMN units integer NOT NULL DEFAULT 3;
            UPDATE inventory SET "Comment"='changed', units=5 WHERE sku=7;
            INSERT INTO keep VALUES (3,30);
            COMMIT
            """,
        )
        assert read("inventory", "r['sku'], r['Comment'], r['price'], r['units']") == "7|changed|25.000|5"
        assert read("keep", "r['id'],r['amount']") == "1|10\n2|20\n3|30"
        revision = node.pg(
            "SELECT schema_revision,last_schema_event FROM prism.mirrors WHERE source_oid='inventory'::regclass;"
        )
        assert revision == "3|ALTER TABLE", revision
        node.pg("BEGIN; ALTER TABLE inventory ADD COLUMN aborted bigint; ROLLBACK;")
        assert node.pg(
            "SELECT schema_revision,last_schema_event FROM prism.mirrors WHERE source_oid='inventory'::regclass;"
        ) == revision

        apply("inventory", "UPDATE inventory SET sku=8, price=51.125, active=false WHERE sku=7")
        assert read("inventory", "r['sku'],r['price'],r['active']::boolean") == "8|51.125|f"
        apply("inventory", """
              UPDATE inventory SET "Comment"=(SELECT string_agg(md5(i::text),'')
              FROM generate_series(1,1000) i) WHERE sku=8
              """)
        apply("inventory", "UPDATE inventory SET units=7 WHERE sku=8")
        assert read("inventory", "length(r['Comment']::text),r['units']") == "32000|7"
        rows_at_snapshot = node.pg("SELECT snapshot_rows FROM prism.status WHERE source='inventory'::regclass;")
        apply("inventory", "BEGIN; TRUNCATE inventory; "
              "INSERT INTO inventory(sku,price) VALUES (11,15.000),(12,16.000); COMMIT")
        assert read("inventory", "r['sku'],r['price'],r['units']") == "11|15.000|3\n12|16.000|3"
        assert node.pg("SELECT snapshot_rows FROM prism.status WHERE source='inventory'::regclass;") == rows_at_snapshot

        apply("keep", "BEGIN; ALTER TABLE inventory ADD COLUMN special numeric(8,2) DEFAULT 'NaN'; "
              "INSERT INTO keep VALUES (4,40); COMMIT")
        wait_for(lambda: node.pg("SELECT state FROM prism.status WHERE source='inventory'::regclass;"), "invalid")
        assert node.pg("SELECT reason FROM prism.status WHERE source='inventory'::regclass;") == (
            "source_data_not_representable"
        )
        assert read("keep", "r['id'],r['amount']") == "1|10\n2|20\n3|30\n4|40"
        apply("inventory", "UPDATE inventory SET special=1.25")
        assert read("inventory", "r['sku'],r['special']") == "11|1.25\n12|1.25"

        apply("schema_only", "CREATE TABLE schema_only(id bigint PRIMARY KEY, note varchar(12) NOT NULL, obsolete int); "
              "INSERT INTO schema_only VALUES (1,'initial',10); SELECT prism.create_mirror('schema_only')")
        initial_locator = node.pg("SELECT pg_relation_filenode('schema_only');")
        apply("schema_only", """
              BEGIN;
              UPDATE schema_only SET note='old WAL' WHERE id=1;
              INSERT INTO schema_only VALUES (2,'before DDL',20);
              ALTER TABLE schema_only RENAME COLUMN note TO memo;
              ALTER TABLE schema_only DROP COLUMN obsolete,
                  ALTER COLUMN memo TYPE varchar(36),
                  ALTER COLUMN memo DROP NOT NULL,
                  ADD COLUMN score numeric(8,2) NOT NULL DEFAULT 2.50,
                  ADD COLUMN label text DEFAULT 'a''b';
              INSERT INTO schema_only VALUES (3,NULL,3.75,'after DDL');
              COMMIT
              """)
        assert node.pg("SELECT pg_relation_filenode('schema_only');") == initial_locator
        assert read("schema_only", "r['id'],r['memo'],r['score'],r['label']") == (
            "1|old WAL|2.50|a'b\n2|before DDL|2.50|a'b\n3||3.75|after DDL"
        )
        assert node.pg("SELECT snapshot_rows FROM prism.status WHERE source='schema_only'::regclass;") == "1"
        apply("schema_only", "ALTER TABLE schema_only ALTER COLUMN score SET DEFAULT 4.50; "
              "INSERT INTO schema_only(id) VALUES (4)")
        assert read("schema_only", "r['id'],r['score']") == "1|2.50\n2|2.50\n3|3.75\n4|4.50"
        assert node.pg("SELECT snapshot_rows FROM prism.status WHERE source='schema_only'::regclass;") == "1"

        # The committed schema alone cannot tell us whether the old key was in WAL.
        apply("keys", """
            CREATE TABLE keys(id int, region int, amount int, PRIMARY KEY(id,region));
            INSERT INTO keys VALUES(1,1,101),(2,1,102),(3,1,103);
            SELECT prism.create_mirror('keys')
        """)
        drop = "ALTER TABLE keys DROP CONSTRAINT keys_pkey;"
        restore = "ALTER TABLE keys ADD PRIMARY KEY(id,region);"
        nothing = "ALTER TABLE keys REPLICA IDENTITY NOTHING;"
        default = "ALTER TABLE keys REPLICA IDENTITY DEFAULT;"
        rows = "SELECT id,region,amount FROM keys ORDER BY id,region;"
        for change in (
            drop + "UPDATE keys SET id=8 WHERE id=1;" + restore,
            nothing + "UPDATE keys SET id=9 WHERE id=8;" + default,
            drop + "ALTER TABLE keys ADD PRIMARY KEY(id); UPDATE keys SET region=2 WHERE id=9;" + drop + restore,
            drop + "DELETE FROM keys WHERE id=2;" + restore,
            nothing + "DELETE FROM keys WHERE id=3;" + default,
        ):
            lsn = apply("keys", "BEGIN; " + change + " COMMIT")
            assert node.pg(f"SELECT prism.wait_until_applied('{lsn}', 5000)") == "t"
            compare(rows, lsn)
            compare("SELECT count(*),sum(amount) FROM keys;", lsn)

        # Snapshot, CDC, and a fast ADD COLUMN default must preserve the same instant.
        lsn = apply("moments", """
            CREATE TABLE moments(id int PRIMARY KEY, ts timestamp, tz timestamptz);
            INSERT INTO moments VALUES
              (1,'0001-02-03 11:22:33.456789 BC','0001-02-03 11:22:33.456789+00 BC'),
              (2,'-infinity','infinity'),(3,'infinity','-infinity'),(4,NULL,NULL);
            SELECT prism.create_mirror('moments')
        """)
        compare("SELECT id,ts,tz FROM moments ORDER BY id;", lsn)
        lsn = apply("moments", """
            UPDATE moments SET ts='0999-01-01 10:00:00 BC', tz='0999-01-01 10:00:00+08 BC' WHERE id=4;
            ALTER TABLE moments ADD COLUMN origin timestamp DEFAULT '0001-01-01 BC',
                ADD COLUMN instant timestamptz DEFAULT '0001-01-01 12:23:34+00 BC'
        """)
        compare("SELECT id,ts,tz,origin,instant FROM moments ORDER BY id;", lsn)
        compare("SELECT count(*) FROM moments WHERE ts < timestamp '0001-01-01';", lsn)

        # A valid PG value beyond the adapter's range only invalidates this table.
        apply("keep", """BEGIN;
            INSERT INTO moments(id,ts) VALUES (5,'294276-12-31 23:59:59.999999');
            INSERT INTO keep VALUES (5,50);
            COMMIT""")
        wait_for(lambda: node.pg("SELECT reason FROM prism.status WHERE source='moments'::regclass;"),
                 "source_data_not_representable")
        assert node.pg("SET prism.require_mirror=on; SELECT sum(amount) FROM keep;") == "150"
        lsn = apply("moments", "UPDATE moments SET ts='294246-12-31 23:59:59.999999' WHERE id=5")
        compare("SELECT id,ts FROM moments ORDER BY id;", lsn)

        assert node.pg("SELECT snapshot_rows FROM prism.status WHERE source='keep'::regclass;") == "1"
        assert node.pg("SELECT prism.reader_sql('keep'::regclass);") == reader
        assert node.pg("SELECT worker_pid,slot_name FROM prism.status,pg_replication_slots "
                       "WHERE source='keep'::regclass AND plugin='pg_prism';") == f"{pid}|{slot}"
        node.stop()
        node.start()
        wait_for(lambda: caught_up("keys", lsn), "t")
        compare(rows, lsn)
        compare("SELECT id,ts,tz,origin,instant FROM moments ORDER BY id;", lsn)
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-26:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    parser.add_argument("--duckdb-extension-dir", type=Path)
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-ddl-", dir="/tmp") as directory:
        ddl_test(Node(options.pg_bin.resolve(), options.duckdb_extension_dir and options.duckdb_extension_dir.resolve(),
                      Path(directory).resolve()))
    print("PASS: DDL, transient replica identities, timestamp bounds, unaffected mirrors and restart")
