#!/usr/bin/env python3
"""Exercise a mirror at the PostgreSQL 19 Heap column limit."""

import argparse
from pathlib import Path
import tempfile

from recovery import Node
from smoke import wait_for


def wide_table_test(node):
    def compare(query):
        native = node.pg(query)
        assert node.pg("SET prism.require_mirror=on; " + query) == native
        return native

    def apply(table, sql):
        lsn = node.pg(f"{sql}; SELECT pg_current_wal_flush_lsn();").splitlines()[-1]
        wait_for(lambda: node.pg(
            f"SELECT state='ready' AND applied_lsn >= '{lsn}' "
            f"FROM prism.status WHERE source='{table}'::regclass;"
        ), "t", timeout=30)

    try:
        node.initialize()
        node.start()
        columns = ", ".join(f"c{i} smallint" for i in range(1, 1601))
        first_row = ", ".join(str(i) for i in range(1, 1601))
        node.pg(
            "CREATE EXTENSION pg_prism CASCADE;"
            f"CREATE TABLE wide({columns}, PRIMARY KEY (c1600, c1));"
            f"INSERT INTO wide VALUES ({first_row});"
            "INSERT INTO wide(c1, c65, c1600) VALUES (2, 165, 2000);"
            "SELECT prism.create_mirror('wide');"
        )
        wait_for(lambda: node.pg("SELECT state FROM prism.status;"), "ready", timeout=30)
        snapshot = compare("SELECT * FROM wide ORDER BY c1600, c1;")
        assert snapshot.splitlines()[0].split("|") == first_row.split(", ")

        apply(
            "wide",
            "BEGIN;"
            "UPDATE wide SET c65=965, c1600=1601 WHERE c1600=1600;"
            "DELETE FROM wide WHERE c1600=2000;"
            "INSERT INTO wide(c1, c65, c1600) VALUES (3, NULL, 3000);"
            "COMMIT"
        )
        query = "SELECT c1, c65, c1600 FROM wide ORDER BY c1600, c1;"
        assert compare(query) == "1|965|1601\n3||3000"
        compare("SELECT * FROM wide ORDER BY c1600, c1;")

        node.stop()
        node.start()
        wait_for(lambda: node.pg("SELECT state FROM prism.status;"), "ready", timeout=30)
        assert "pg_prism resumed mirror from" in node.log.read_text()
        assert compare(query) == "1|965|1601\n3||3000"

        apply("wide", "ALTER TABLE wide DROP COLUMN c64; ALTER TABLE wide RENAME COLUMN c1599 TO late; "
              "UPDATE wide SET c65=66, late=999 WHERE c1600=1601")
        assert compare("SELECT c1, c65, late, c1600 FROM wide ORDER BY c1600, c1;") == (
            "1|66|999|1601\n3|||3000"
        )
        compare("SELECT * FROM wide ORDER BY c1600, c1;")

        columns = ", ".join(f"c{i} smallint" for i in range(2, 65))
        node.pg(f"CREATE TABLE growing(id int PRIMARY KEY, {columns});"
                "INSERT INTO growing(id, c64) VALUES (1, 64);"
                "SELECT prism.create_mirror('growing');")
        growing_status = "FROM prism.status WHERE source='growing'::regclass;"
        wait_for(lambda: node.pg("SELECT state " + growing_status), "ready", timeout=30)
        apply("growing", "INSERT INTO growing(id, c64) VALUES (2, 640)")
        apply("growing", "ALTER TABLE growing ADD COLUMN c65 smallint DEFAULT 65; "
              "UPDATE growing SET c65=650 WHERE id=2")
        assert compare("SELECT id, c64, c65 FROM growing ORDER BY id;") == "1|64|65\n2|640|650"
        assert node.pg("SELECT snapshot_rows " + growing_status) == "1"
    except Exception:
        if node.log.exists():
            print("\n".join(node.log.read_text().splitlines()[-30:]))
        raise
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-wide-", dir="/tmp") as directory:
        wide_table_test(Node(args.pg_bin.resolve(), None, Path(directory).resolve()))
    print("PASS: 1600-column snapshot, full projection, composite-key CDC, restart, and in-place wide-table DDL")
