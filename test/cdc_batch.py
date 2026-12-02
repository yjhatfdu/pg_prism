#!/usr/bin/env python3
"""Verify CDC statement selection and committed mirror contents."""

import argparse
from pathlib import Path
import tempfile

from recovery import Node
from smoke import wait_for


def cdc_batch_test(node):
    tables = {
        "ledger": ('"region code",id,qty,"amount sum",deleted', '"region code",id'),
        "seen": ("id,region", "id,region"),
        "readings": ("id,f,g", "id"),
    }

    def ready():
        wait_for(lambda: node.pg("SELECT count(*) FROM prism.status WHERE state='ready';"),
                 str(len(tables)))

    def mirror_rows(table, columns):
        names = [column.strip('"') for column in columns.split(",")]
        projection = ",".join(f"r['{name}']" for name in names)
        return node.pg(
            "SELECT duckdb.load_extension('quack');\n"
            f"SELECT prism.reader_sql('{table}'::regclass) AS mirror_sql \\gset\n"
            f"SELECT {projection} FROM duckdb.query(:'mirror_sql') AS r;"
        )

    def normalize_signed_zero(rows):
        return [tuple("0" if value == "-0" else value for value in line.split("|"))
                for line in rows.splitlines()]

    def compare():
        for table, (columns, keys) in tables.items():
            expected = node.pg(f"SELECT {columns} FROM {table} ORDER BY {keys};")
            actual = mirror_rows(table, columns)
            if table == "readings":
                assert normalize_signed_zero(actual) == normalize_signed_zero(expected), (table, actual, expected)
            else:
                assert actual == expected, (table, actual, expected)

    def apply(statements, expected):
        offset = node.log.stat().st_size
        lsn = node.pg("BEGIN; " + statements + " COMMIT; SELECT pg_current_wal_insert_lsn();")
        assert node.pg(f"SELECT prism.wait_until_applied('{lsn}', 10000);") == "t"
        with node.log.open("rb") as log:
            log.seek(offset)
            lines = log.read().decode().splitlines()
        messages = [line.split("pg_prism CDC batch for mirror ", 1)[1] for line in lines
                    if "pg_prism CDC batch for mirror " in line]
        assert sorted(messages) == sorted(f"{oids[table]}: {method}" for table, method in expected.items()), messages
        compare()

    try:
        node.initialize()
        with (node.data / "postgresql.conf").open("a") as config:
            config.write("log_min_messages = debug1\n")
        node.start()
        node.pg("""
            CREATE EXTENSION pg_prism CASCADE;
            CREATE TABLE ledger(id bigint, "region code" varchar(24), qty int NOT NULL,
                                "amount sum" numeric(20,4), deleted text,
                                PRIMARY KEY ("region code",id));
            CREATE TABLE seen(region text, id integer, PRIMARY KEY (id,region));
            CREATE TABLE readings(id bigint PRIMARY KEY, f real, g double precision);
            INSERT INTO ledger VALUES (1,'north',10,10.5,'seed'), (2,'north',20,NULL,NULL),
                                      (1,'south',30,30.5,'keep');
            INSERT INTO seen VALUES ('north',1), ('north',2);
            INSERT INTO readings VALUES (1,0,0), (3,1.25,-2.5);
            SELECT prism.create_mirror('ledger'), prism.create_mirror('seen'),
                   prism.create_mirror('readings');
        """)
        ready()
        oids = {table: node.pg(f"SELECT '{table}'::regclass::oid;") for table in tables}
        compare()
        apply("""
            INSERT INTO ledger VALUES (4,'north',40,NULL,'new'), (2,'south',21,0,NULL);
            INSERT INTO readings VALUES (2,'-0.0','-0.0');
        """, {"ledger": "INSERT", "readings": "INSERT"})
        apply("""
            DELETE FROM ledger WHERE id=2 AND "region code"='north';
            DELETE FROM readings WHERE id=2;
        """, {"ledger": "DELETE", "readings": "DELETE"})
        apply("""
            UPDATE ledger SET qty=qty+4, "amount sum"=NULL WHERE id=1 AND "region code"='south';
            UPDATE ledger SET qty=qty+7 WHERE id=1 AND "region code"='south';
            UPDATE ledger SET id=7, "region code"='east', "amount sum"=0.0001
             WHERE id=2 AND "region code"='south';
            DELETE FROM ledger WHERE id=1 AND "region code"='north';
            INSERT INTO ledger VALUES (1,'north',99,8.1234,NULL);
            UPDATE seen SET id=id WHERE id=1;
            DELETE FROM seen WHERE id=2;
            INSERT INTO seen VALUES ('south',3);
            UPDATE readings SET f='-0.0', g='-0.0' WHERE id=1;
            UPDATE readings SET f=-1.25, g=NULL WHERE id=3;
        """, {"ledger": "MERGE", "seen": "MERGE", "readings": "MERGE"})
        apply("UPDATE readings SET f=NULL, g=2.5 WHERE id=3;", {"readings": "MERGE"})

        offset = node.log.stat().st_size
        node.stop()
        with (node.data / "postgresql.conf").open("a") as config:
            config.write("prism.flush_at_wal_end = off\nprism.flush_ms = 10000\nprism.batch_rows = 2\n")
        node.start()
        ready()
        with node.log.open("rb") as log:
            log.seek(offset)
            assert b"pg_prism resumed mirror from" in log.read()
        compare()
        apply("INSERT INTO ledger VALUES (5,'west',5,50.1,NULL), (6,'west',6,NULL,NULL);",
              {"ledger": "INSERT"})

        # A committed delete and reinsert can collapse to a single live row.
        lsn = node.pg("DELETE FROM ledger WHERE id=1 AND \"region code\"='north'; "
                      "SELECT pg_current_wal_insert_lsn();")
        wait_for(lambda: node.pg(f"SELECT decoded_lsn >= '{lsn}' AND applied_lsn < '{lsn}' "
                                 "FROM prism.status WHERE source='ledger'::regclass;"), "t", timeout=5)
        apply("INSERT INTO ledger VALUES (1,'north',123,2.5,NULL), (8,'east',8,NULL,NULL); "
              "INSERT INTO seen VALUES ('west',4);",
              {"ledger": "MERGE", "seen": "INSERT"})
        apply("""
            UPDATE ledger SET qty=123;
            TRUNCATE ledger;
            INSERT INTO ledger VALUES (1,'north',7,0.5,'after truncate'), (2,'north',8,NULL,NULL);
        """, {"ledger": "INSERT"})
        print("PASS: CDC INSERT, DELETE and MERGE, composite keys, floating-point CDC, restart and TRUNCATE",
              flush=True)
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-45:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    parser.add_argument("--duckdb-extension-dir", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-cdc-", dir="/tmp") as directory:
        cdc_batch_test(Node(args.pg_bin.resolve(), args.duckdb_extension_dir and args.duckdb_extension_dir.resolve(),
                            Path(directory).resolve()))
