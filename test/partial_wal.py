#!/usr/bin/env python3
"""A partial WAL tail must not delay application of an earlier commit."""

import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

from recovery import Node
from smoke import run, wait_for


def check_partial_wal(node):
    # Keep catalog hint bits and autovacuum from generating unrelated WAL.
    run([node.bindir / "initdb", "-D", node.data, "-U", "prism_test", "-A", "trust",
         "--no-locale", "--no-data-checksums", "-E", "UTF8"])
    node.configure()
    with (node.data / "postgresql.conf").open("a") as config:
        config.write("autovacuum = off\nwal_writer_delay = 10ms\nwal_writer_flush_after = 0\n")
    try:
        node.start()
        node.pg("CREATE EXTENSION pg_prism CASCADE; CREATE TABLE orders(id integer PRIMARY KEY); "
                "SELECT prism.create_mirror('orders');")
        wait_for(lambda: node.pg("SELECT sync_state FROM prism.status;"), "caught_up")
        worker_pid = int(node.pg("SELECT worker_pid FROM prism.node_status;"))
        psql = [node.bindir / "psql", "-XAtq", "-vON_ERROR_STOP=1", *node.connection, "-d", "postgres"]
        with subprocess.Popen(psql, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as writer:
            os.kill(worker_pid, signal.SIGSTOP)
            try:
                committed = node.pg("INSERT INTO orders VALUES (1); SELECT pg_current_wal_flush_lsn();")
                # Keep the writer transaction open so only full WAL pages flush.
                writer.stdin.write(
                    "BEGIN; SELECT pg_logical_emit_message(true, 'prism-test', repeat('x', 65536), false);\n"
                )
                writer.stdin.flush()
                record_end = writer.stdout.readline().strip()
                assert record_end, "the test transaction did not write a WAL record"
                wait_for(lambda: node.pg(
                    f"SELECT pg_current_wal_flush_lsn() > '{committed}'::pg_lsn "
                    f"AND pg_current_wal_flush_lsn() < '{record_end}'::pg_lsn;"
                ), "t", timeout=10)
            finally:
                os.kill(worker_pid, signal.SIGCONT)

            result = node.pg(f"SELECT prism.wait_until_applied('{committed}', 3000), "
                             f"pg_current_wal_flush_lsn() < '{record_end}'::pg_lsn;")
            assert result == "t|t", f"CDC must apply {committed} before the WAL record at {record_end} is flushed: {result}"
            writer.communicate("ROLLBACK;\n", timeout=15)
        assert node.pg("SET prism.require_mirror=on; SELECT count(*) FROM orders;") == "1"
    finally:
        node.stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-bin", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="prism-partial-wal-", dir="/tmp") as scratch:
        check_partial_wal(Node(args.pg_bin.resolve(), None, Path(scratch)))
    print("PASS: a partially flushed WAL record does not hold back an earlier commit")
