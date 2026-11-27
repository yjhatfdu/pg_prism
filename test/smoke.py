#!/usr/bin/env python3
"""Exercise the installed extensions in an isolated PostgreSQL 19 cluster."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import socket
import subprocess
import tempfile
import time


def run(args, sql=None, timeout=30, check=True):
    result = subprocess.run(args, input=sql, capture_output=True, text=True, timeout=timeout)
    if check and result.returncode:
        raise RuntimeError(result.stderr.strip() or result.stdout.strip())
    return result


def wait_for(fetch, expected, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = fetch()
        if value == expected:
            return value
        time.sleep(0.1)
    raise AssertionError(f"expected {expected!r}, got {value!r}")


def free_port():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def config_path(path):
    return "'" + str(path).replace("'", "''").replace("\\", "\\\\") + "'"


def smoke(bindir, extension_dir, root):
    data = root / "pgdata"
    mirror_dir = root / "mirrors"
    mirror_dir.mkdir(mode=0o700)
    quack_port = free_port()

    run([bindir / "initdb", "-D", data, "-U", "prism_test", "-A", "trust", "--no-locale", "-E", "UTF8"])
    with (data / "postgresql.conf").open("a") as config:
        config.write(
            "\nlisten_addresses = ''\n"
            f"unix_socket_directories = {config_path(root)}\n"
            "wal_level = logical\n"
            "shared_preload_libraries = 'pg_duckdb,pg_prism'\n"
            "output_plugin_libraries = 'pgoutput,test_decoding,pg_prism'\n"
            "prism.database = 'postgres'\n"
            f"prism.directory = {config_path(mirror_dir)}\n"
            f"prism.extension_directory = {config_path(extension_dir)}\n"
            f"duckdb.extension_directory = {config_path(extension_dir)}\n"
            f"prism.quack_port = {quack_port}\n"
            "prism.poll_ms = 30\n"
            "prism.batch_rows = 3\n"
            "prism.flush_ms = 600\n"
        )

    pg_ctl = [bindir / "pg_ctl", "-D", data, "-w"]
    psql = [bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", "-h", root, "-p", "5432",
            "-U", "prism_test", "-d", "postgres"]
    log = root / "postgres.log"

    def pg(sql):
        return run(psql, sql).stdout.strip()

    def reject(sql, error):
        result = run(psql, sql, check=False)
        assert result.returncode and error in result.stderr, result.stderr

    def read(aggregate=False, source=None):
        columns = ("r['row_count'], r['total_amount']" if aggregate else "r['id'], r['amount']")
        args = f"'{source}'::regclass, " if source else ""
        return pg(
            "SELECT duckdb.load_extension('quack');\n"
            f"SELECT prism.reader_sql({args}{str(aggregate).lower()}) AS mirror_sql \\gset\n"
            f"SELECT {columns} FROM duckdb.query(:'mirror_sql') AS r;\n"
        )

    def wait_ready():
        wait_for(lambda: pg("SELECT state FROM prism.status;"), "ready")

    def update_lsn(key):
        return pg(f"UPDATE orders SET amount=amount WHERE id={key}; SELECT pg_current_wal_flush_lsn();")

    def applied(lsn):
        return pg(f"SELECT COALESCE(applied_lsn >= '{lsn}', false) FROM prism.status;")

    try:
        run(pg_ctl + ["-l", log, "start"])
        assert pg("SHOW server_version;").split(".")[0] == "19"
        assert pg(
            "BEGIN; CREATE EXTENSION pg_prism CASCADE; "
            "SELECT extversion FROM pg_extension WHERE extname='pg_prism'; ROLLBACK;"
        ) == "0.1.8"
        pg(
            "CREATE EXTENSION pg_prism VERSION '0.1.0' CASCADE;"
            "CREATE TABLE orders(id bigint PRIMARY KEY, amount bigint);"
            "CREATE TABLE wrong_type(id int PRIMARY KEY, amount jsonb);"
            "CREATE TABLE wal_barrier(id int);"
            "INSERT INTO orders VALUES (1,20),(2,15),(3,NULL);"
        )
        reject("SELECT prism.create_mirror('wrong_type');", "unsupported column type")
        pg("SELECT prism.create_mirror('orders');")
        pg("ALTER EXTENSION pg_prism UPDATE TO '0.1.4';")
        assert pg("SELECT source_oid::regclass FROM prism.mirrors;") == "orders"
        wait_ready()
        reject("SELECT prism.create_mirror('orders');", "duplicate key")

        initial = "1|20\n2|15\n3|"
        with ThreadPoolExecutor(max_workers=2) as clients:
            reads = list(clients.map(lambda _: read(), range(2)))
        assert reads == [initial, initial], reads
        assert read(aggregate=True) == "3|35"
        assert pg("SELECT snapshot_rows, snapshot_complete, node_role FROM prism.status;") == "3|t|primary"
        worker = pg("SELECT worker_pid FROM prism.status;")
        reader = pg("SELECT prism.reader_sql();")
        generation = int(pg("SELECT prism.rebuild_mirrors();"))
        wait_for(
            lambda: pg("SELECT state = 'ready' AND sync_state = 'caught_up' AND "
                       f"rebuild_generation = {generation} FROM prism.status;"),
            "t",
        )
        assert pg("SELECT worker_pid FROM prism.status;") == worker
        assert pg("SELECT prism.reader_sql();") == reader

        started = time.monotonic()
        lsn = update_lsn(1)
        wait_for(lambda: applied(lsn), "t")
        assert time.monotonic() - started < 0.55

        run(pg_ctl + ["-m", "fast", "stop"])
        with (data / "postgresql.conf").open("a") as config:
            config.write("\nprism.flush_at_wal_end = off\n")
        run(pg_ctl + ["-l", log, "start"])
        wait_ready()

        lsn = update_lsn(1)
        started = time.monotonic()
        time.sleep(0.15)
        assert applied(lsn) == "f"
        wait_for(lambda: applied(lsn), "t")
        assert time.monotonic() - started >= 0.45

        started = time.monotonic()
        lsn = update_lsn(1)
        time.sleep(0.08)
        assert applied(lsn) == "f"
        update_lsn(2)
        time.sleep(0.08)
        last_lsn = update_lsn(3)
        wait_for(lambda: applied(last_lsn), "t")
        assert time.monotonic() - started < 0.55

        with subprocess.Popen(psql, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as writer:
            writer.stdin.write("BEGIN; INSERT INTO orders VALUES (4,5),(5,8); SELECT 'staged';\n")
            writer.stdin.flush()
            assert writer.stdout.readline().strip() == "staged"
            pg("INSERT INTO wal_barrier VALUES (1);")
            time.sleep(0.2)
            assert read() == initial
            writer.stdin.write(
                "UPDATE orders SET id=10, amount=45 WHERE id=1;"
                "UPDATE orders SET amount=30 WHERE id=2;"
                "DELETE FROM orders WHERE id=4; COMMIT;\n"
            )
            writer.stdin.close()
            assert writer.wait(timeout=10) == 0

        pg("BEGIN; DELETE FROM orders WHERE id=5; INSERT INTO orders VALUES (6,47); ROLLBACK;")
        wait_for(read, "2|30\n3|\n5|8\n10|45")
        assert read() == pg("SELECT id, amount FROM orders ORDER BY id;")

        pg("INSERT INTO orders SELECT id, id FROM generate_series(100, 12100) AS id;")
        expected = pg("SELECT count(*), sum(amount) FROM orders;")
        wait_for(lambda: read(aggregate=True), expected)
        assert pg(
            "SELECT confirmed_flush_lsn >= applied_lsn "
            "FROM pg_replication_slots, prism.status WHERE plugin='pg_prism';"
        ) == "t"

        reject(
            "SELECT duckdb.load_extension('quack');\n"
            "SELECT replace(prism.reader_sql(), 'SELECT * FROM prism_mirror.r_' || "
            "'orders'::regclass::oid || ' ORDER BY 1', 'DELETE FROM prism_mirror.r_' || "
            "'orders'::regclass::oid) AS mirror_sql \\gset\n"
            "SELECT * FROM duckdb.query(:'mirror_sql') AS r;\n",
            "Authorization failed",
        )
        assert read(aggregate=True) == expected

        worker = int(pg("SELECT worker_pid FROM prism.status;"))
        assert pg(f"SELECT pg_terminate_backend({worker}, 10000);") == "t"
        pg("INSERT INTO orders VALUES (-1,-50);")
        wait_ready()
        assert int(pg("SELECT worker_pid FROM prism.status;")) != worker
        assert read(aggregate=True) == pg("SELECT count(*), sum(amount) FROM orders;")
        assert pg("SELECT count(*) FROM pg_replication_slots WHERE plugin='pg_prism';") == "1"

        worker = int(pg("SELECT worker_pid FROM prism.status;"))
        reader = pg("SELECT prism.reader_sql();")
        lsn = pg("TRUNCATE orders; INSERT INTO orders VALUES (9,NULL),(10,90); "
                 "SELECT pg_current_wal_flush_lsn();")
        wait_for(
            lambda: pg("SELECT COALESCE(state = 'ready' AND "
                       f"applied_lsn >= '{lsn}', false) FROM prism.status;"),
            "t",
        )
        assert int(pg("SELECT worker_pid FROM prism.status;")) == worker
        assert pg("SELECT prism.reader_sql();") == reader
        assert read() == "9|\n10|90"

        pg("ALTER TABLE orders ALTER COLUMN amount TYPE numeric;")
        reject("SELECT prism.reader_sql();", "not ready")
        wait_for(lambda: pg("SELECT state FROM prism.status;"), "invalid")
        pg("ALTER TABLE orders ALTER COLUMN amount TYPE bigint;")
        wait_ready()
        assert int(pg("SELECT worker_pid FROM prism.status;")) == worker
        assert pg("SELECT prism.reader_sql();") == reader
        assert read() == "9|\n10|90"

        original = pg("SELECT source::oid FROM prism.status;")
        pg("DROP TABLE orders; CREATE TABLE orders(id bigint PRIMARY KEY, amount bigint); "
           "INSERT INTO orders VALUES (70,700);")
        reject("SELECT prism.reader_sql();", "not ready")
        wait_for(lambda: pg("SELECT state FROM prism.status;"), "invalid")
        assert pg("SELECT source::oid FROM prism.status;") == original
        pg("SELECT prism.drop_mirror();")
        pg("SELECT prism.create_mirror('orders');")
        wait_ready()
        assert int(pg("SELECT worker_pid FROM prism.status;")) == worker
        assert read() == "70|700"

        pg("INSERT INTO orders VALUES (71,750);")
        wait_for(read, "70|700\n71|750")
        reader = pg("SELECT prism.reader_sql('orders'::regclass);")
        pg("CREATE TABLE items(id bigint PRIMARY KEY, amount bigint); "
           "INSERT INTO items VALUES (70,710); SELECT prism.create_mirror('items');")
        wait_for(lambda: pg("SELECT count(*) FROM prism.status WHERE state='ready';"), "2")
        assert pg("SELECT count(DISTINCT worker_pid) FROM prism.status;") == "1"
        assert pg("SELECT count(*) FROM pg_replication_slots WHERE plugin='pg_prism';") == "1"
        assert int(pg("SELECT worker_pid FROM prism.status WHERE source = 'items'::regclass;")) == worker
        assert pg("SELECT prism.reader_sql('orders'::regclass);") == reader
        assert pg("SELECT snapshot_rows FROM prism.status WHERE source='orders'::regclass;") == "1"
        assert read(source="orders") == "70|700\n71|750"
        assert read(source="items") == "70|710"
        pg("BEGIN; UPDATE orders SET amount=701 WHERE id=70; "
           "UPDATE items SET amount=711 WHERE id=70; COMMIT;")
        wait_for(lambda: read(source="orders"), "70|701\n71|750")
        assert read(source="items") == "70|711"

        old_source = pg("SELECT 'orders'::regclass::oid;")
        old_reader = pg("SELECT prism.reader_sql('orders'::regclass, false);")
        pg("BEGIN; DROP TABLE orders; ROLLBACK;")
        assert read(source="orders") == "70|701\n71|750"
        pg("DROP TABLE orders;")
        wait_for(lambda: pg(f"SELECT state FROM prism.status WHERE source::oid = {old_source};"), "invalid")
        reject(
            f"SELECT duckdb.load_extension('quack');\n"
            f"SELECT * FROM duckdb.query($reader${old_reader}$reader$) AS r;\n",
            "does not exist",
        )
        assert int(pg("SELECT worker_pid FROM prism.status WHERE source = 'items'::regclass;")) == worker
        assert read(source="items") == "70|711"
        pg("SELECT prism.drop_mirror(" + old_source + "::oid);")
        assert pg("SELECT count(*) FROM prism.mirrors;") == "1"

        item_oid = int(pg("SELECT 'items'::regclass::oid;"))
        database_oid = int(pg("SELECT oid FROM pg_database WHERE datname = current_database();"))
        mirror_file = mirror_dir / f"prism_{database_oid}.duckdb"

        def stored_mirror_count():
            return pg(
                f"SELECT duckdb.raw_query($duck$ATTACH '{mirror_file}' AS inspect (READ_ONLY)$duck$);\n"
                f"SELECT r['n'] FROM duckdb.query($duck$SELECT count(*) AS n FROM duckdb_tables() "
                f"WHERE database_name='inspect' AND schema_name='prism_mirror' "
                f"AND table_name='r_{item_oid}'$duck$) AS r;"
            )

        run(pg_ctl + ["-m", "fast", "stop"])
        with (data / "postgresql.conf").open("a") as config:
            config.write("\nshared_preload_libraries = 'pg_duckdb'\n")
        run(pg_ctl + ["-l", log, "start"])
        pg("DROP TABLE items;")
        assert stored_mirror_count() == "1"
        run(pg_ctl + ["-m", "fast", "stop"])
        with (data / "postgresql.conf").open("a") as config:
            config.write("\nshared_preload_libraries = 'pg_duckdb,pg_prism'\n")
        run(pg_ctl + ["-l", log, "start"])
        wait_for(lambda: pg("SELECT state FROM prism.status;"), "invalid")
        with socket.create_connection(("127.0.0.1", quack_port), timeout=2):
            pass
        run(pg_ctl + ["-m", "fast", "stop"])
        with (data / "postgresql.conf").open("a") as config:
            config.write("\nshared_preload_libraries = 'pg_duckdb'\n")
        run(pg_ctl + ["-l", log, "start"])
        assert stored_mirror_count() == "0"

        log_text = log.read_text()
        assert "was terminated by signal" not in log_text and "PANIC:" not in log_text
    except Exception:
        if log.exists():
            print("\n".join(log.read_text().splitlines()[-24:]))
        raise
    finally:
        if (data / "postmaster.pid").exists():
            run(pg_ctl + ["-m", "fast", "stop"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    parser.add_argument("--duckdb-extension-dir", type=Path, required=True)
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="pg-prism-", dir="/tmp") as directory:
        smoke(options.pg_bin.resolve(), options.duckdb_extension_dir.resolve(), Path(directory).resolve())
    print("PASS: snapshot, shared Quack, CDC, flush policies, authorization and in-worker DDL rebuilds")
