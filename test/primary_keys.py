#!/usr/bin/env python3
"""Verify text, UUID and composite mirror keys through bootstrap, CDC and resume."""

import argparse
from pathlib import Path
import tempfile

from recovery import Node
from smoke import free_port, wait_for


def primary_key_test(node):
    def apply(sql):
        lsn = node.pg(f"{sql}; SELECT pg_current_wal_flush_lsn();").splitlines()[-1]
        wait_for(lambda: node.pg(
            "SELECT count(*)=3 AND bool_and(state='ready' AND applied_lsn >= "
            f"'{lsn}') FROM prism.status;"
        ), "t")

    def matched(source, columns):
        fields = ", ".join(columns)
        values = ", ".join(f"r['{column}']" for column in columns)
        expected = node.pg(f"SELECT {fields} FROM {source};")
        mirrored = node.pg(
            "SELECT duckdb.load_extension('quack');\n"
            f"SELECT prism.reader_sql('{source}'::regclass) AS mirror_sql \\gset\n"
            f"SELECT {values} FROM duckdb.query(:'mirror_sql') AS r;"
        )
        assert sorted(mirrored.splitlines()) == sorted(expected.splitlines()), (source, mirrored, expected)

    def snapshots():
        return node.pg("SELECT source::text, snapshot_rows FROM prism.status ORDER BY source::text;")

    try:
        node.initialize()
        node.start()
        node.pg("CREATE EXTENSION pg_prism VERSION '0.1.4' CASCADE;")
        apply("""
            BEGIN;
            CREATE TABLE products(code varchar(64), amount bigint, tenant text, PRIMARY KEY (tenant, code));
            INSERT INTO products VALUES ('c',1,'ab'), ('bc',2,'a'), ('same',3,'a'), ('same',4,'b');
            CREATE TABLE labels(code text PRIMARY KEY, amount bigint);
            INSERT INTO labels VALUES ('',1), ('a',2), ('A',3), ('中文',4);
            CREATE TABLE jobs(id uuid PRIMARY KEY, amount bigint);
            INSERT INTO jobs VALUES ('00000000-0000-0000-0000-000000000001',1);
            SELECT prism.create_mirror('products'), prism.create_mirror('labels'), prism.create_mirror('jobs');
            COMMIT
        """)
        assert snapshots() == "jobs|1\nlabels|4\nproducts|4"
        assert "ORDER BY 3, 1" in node.pg("SELECT prism.reader_sql('products'::regclass);")
        node.pg("CREATE ROLE prism_monitor; GRANT USAGE ON SCHEMA prism TO prism_monitor; "
                "GRANT SELECT ON prism.status TO prism_monitor; "
                "GRANT EXECUTE ON FUNCTION prism.mirror_progress(oid) TO prism_monitor;")
        assert node.pg("SET ROLE prism_monitor; SELECT count(*) FROM prism.status;") == "3"
        node.pg("ALTER EXTENSION pg_prism UPDATE TO '0.1.5';")
        assert node.pg("SET ROLE prism_monitor; SELECT count(reason) FROM prism.status;") == "0"
        assert snapshots() == "jobs|1\nlabels|4\nproducts|4"

        apply("""
            BEGIN;
            UPDATE products SET amount=10 WHERE tenant='ab' AND code='c';
            UPDATE products SET amount=20 WHERE tenant='a' AND code='bc';
            UPDATE products SET code='b|c' WHERE tenant='a' AND code='bc';
            UPDATE products SET tenant='d' WHERE tenant='a' AND code='same';
            DELETE FROM products WHERE tenant='b' AND code='same';
            INSERT INTO products VALUES ('bc',21,'a'), ('c',30,'b');
            UPDATE products SET amount=31 WHERE tenant='b' AND code='c';
            DELETE FROM labels WHERE code='a';
            UPDATE labels SET code='带''引号' WHERE code='中文';
            UPDATE labels SET amount=99 WHERE code='';
            INSERT INTO labels VALUES ('A',55) ON CONFLICT (code) DO UPDATE SET amount=excluded.amount;
            UPDATE jobs SET id='00000000-0000-0000-0000-000000000002';
            INSERT INTO jobs VALUES ('00000000-0000-0000-0000-000000000001',3);
            DELETE FROM jobs WHERE amount=1;
            COMMIT
        """)
        matched("products", ("code", "tenant", "amount"))
        matched("labels", ("code", "amount"))
        matched("jobs", ("id", "amount"))
        assert snapshots() == "jobs|1\nlabels|4\nproducts|4"
        plan = node.pg("SET prism.enabled=on; EXPLAIN (ANALYZE, COSTS OFF) "
                       "SELECT sum(amount) FROM products WHERE tenant='a' AND code='b|c';")
        assert "Shared DuckDB" in plan, plan

        apply("""
            BEGIN; INSERT INTO products VALUES ('before truncate',10,'z'); TRUNCATE products;
            INSERT INTO products VALUES ('same',7,'a'), ('same',8,'b'), ('c',9,'ab'); COMMIT
        """)
        assert snapshots() == "jobs|1\nlabels|4\nproducts|4"
        matched("products", ("code", "tenant", "amount"))

        apply("ALTER TABLE products DROP CONSTRAINT products_pkey, ADD PRIMARY KEY (code, tenant)")
        assert snapshots() == "jobs|1\nlabels|4\nproducts|3"
        assert "ORDER BY 1, 3" in node.pg("SELECT prism.reader_sql('products'::regclass);")
        matched("products", ("code", "tenant", "amount"))

        node.stop()
        node.start()
        wait_for(lambda: node.pg("SELECT count(*) FROM prism.status WHERE state='ready';"), "3")
        assert "pg_prism resumed mirror from" in node.log.read_text()
        assert snapshots() == "jobs|1\nlabels|4\nproducts|3"
        apply("UPDATE products SET code='after restart' WHERE code='same' AND tenant='b'")
        matched("products", ("code", "tenant", "amount"))

        apply("INSERT INTO products VALUES('another', 42, 'a'); DELETE FROM labels WHERE code='A'")
        quack_before = node.pg("SELECT prism.reader_sql('labels'::regclass);")
        slot_before = node.pg("SELECT slot_name FROM pg_replication_slots WHERE plugin='pg_prism';")
        worker_before = node.pg("SELECT worker_pid FROM prism.node_status;")
        node.pg("SELECT prism.rebuild_mirror('products');")
        wait_for(lambda: node.pg(
            "SELECT state='ready' AND snapshot_rows=4 AND NOT rebuild_pending FROM prism.status "
            "WHERE source='products'::regclass;"
        ), "t")
        assert snapshots() == "jobs|1\nlabels|4\nproducts|4"
        assert node.pg("SELECT prism.reader_sql('labels'::regclass);") == quack_before
        assert node.pg("SELECT slot_name FROM pg_replication_slots WHERE plugin='pg_prism';") == slot_before
        assert node.pg("SELECT worker_pid FROM prism.node_status;") == worker_before
        matched("products", ("code", "tenant", "amount"))
        matched("labels", ("code", "amount"))
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-32:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    parser.add_argument("--duckdb-extension-dir", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-primary-keys-", dir="/tmp") as directory:
        primary_key_test(Node(args.pg_bin.resolve(), args.duckdb_extension_dir.resolve(),
                              Path(directory).resolve(), free_port()))
    print("PASS: text, UUID and composite keys, key updates, DDL, routing, restart and local single-table rebuild")
