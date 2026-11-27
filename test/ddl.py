#!/usr/bin/env python3
"""Verify typed mirrors and single-table schema synchronization."""

import argparse
from pathlib import Path
import tempfile

from recovery import Node
from smoke import free_port, wait_for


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

        assert node.pg("SELECT snapshot_rows FROM prism.status WHERE source='keep'::regclass;") == "1"
        assert node.pg("SELECT prism.reader_sql('keep'::regclass);") == reader
        assert node.pg("SELECT worker_pid,slot_name FROM prism.status,pg_replication_slots "
                       "WHERE source='keep'::regclass AND plugin='pg_prism';") == f"{pid}|{slot}"
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-26:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    parser.add_argument("--duckdb-extension-dir", type=Path, required=True)
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-ddl-", dir="/tmp") as directory:
        ddl_test(Node(options.pg_bin.resolve(), options.duckdb_extension_dir.resolve(),
                      Path(directory).resolve(), free_port()))
    print("PASS: typed schema, in-place and rewriting DDL, transactional DDL, truncation and unaffected mirror")
