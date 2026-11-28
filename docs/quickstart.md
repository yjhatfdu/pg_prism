# Quick start

[中文](quickstart.zh.md) · [Project overview](../README.md)

Create a mirror for a small PostgreSQL Heap table, run an analytical query against it, and confirm that a committed update reaches the mirror.

## 1. Install and start PostgreSQL

Install pg_prism and the matching pg_duckdb adapter. The preview packages target PostgreSQL 18.7 and 19.0. Set `PG_CONFIG` to the target server's `pg_config`. [Install a package](install.md#build-and-install-a-ci-package) · [Build from source](install.md#build-pg_duckdb-with-the-adapter)

Start a disposable cluster from a shell. Run PostgreSQL under your regular account. Authentication for this demo uses a Unix socket inside the private temporary directory.

```sh
pg_bin=$("$PG_CONFIG" --bindir)
demo=$(mktemp -d /tmp/prism-demo.XXXXXX)
mkdir "$demo/socket"
"$pg_bin/initdb" -D "$demo/data" --locale=C --encoding=UTF8 --auth=trust
cat >> "$demo/data/postgresql.conf" <<EOF
listen_addresses = ''
unix_socket_directories = '$demo/socket'
shared_preload_libraries = 'pg_duckdb,pg_prism'
EOF
case "$("$PG_CONFIG" --version)" in
  "PostgreSQL 18."*) printf '%s\n' 'wal_level = logical' >> "$demo/data/postgresql.conf" ;;
esac
"$pg_bin/pg_ctl" -D "$demo/data" -l "$demo/postgres.log" -w start
"$pg_bin/psql" -X -h "$demo/socket" -d postgres -v ON_ERROR_STOP=1
```

For an existing server, add `pg_duckdb` and `pg_prism` to `shared_preload_libraries`. On PostgreSQL 18, also set `wal_level = logical` before restarting. PostgreSQL 19 can activate logical decoding on its default `wal_level = replica` when the first logical slot is created. After restart, connect as a superuser to a UTF-8 database. [Server configuration and deployment](install.md#enable-in-postgresql)

## 2. Register the table

Run this SQL in `psql` with autocommit on.

```sql
CREATE EXTENSION IF NOT EXISTS pg_prism CASCADE;
CREATE SCHEMA prism_demo;

CREATE TABLE prism_demo.orders (
    id bigint PRIMARY KEY,
    amount bigint NOT NULL
);

INSERT INTO prism_demo.orders VALUES (1, 10), (2, 20), (3, 30);
SELECT prism.create_mirror('prism_demo.orders');

SELECT source, state, reason, snapshot_rows
FROM prism.status
WHERE source = 'prism_demo.orders'::regclass
\watch 1
```

The worker starts after the registration commits. Press Ctrl+C when `state` is `ready` and `snapshot_rows` is `3`. The prompt returns to the same `psql` session. If the table stays unready, read the `reason` column, `SELECT * FROM prism.node_status;`, and the server log.

## 3. Verify the mirror query

```sql
SET prism.require_mirror = on;

SELECT sum(amount) AS total FROM prism_demo.orders;
EXPLAIN (ANALYZE, COSTS OFF)
SELECT sum(amount) FROM prism_demo.orders;
```

The total is `60`. The plan shows `Custom Scan (PrismMirrorScan)`, `Execution: Shared DuckDB via pg_duckdb and Quack`, and the DuckDB operator tree. Strict mode returns SQLSTATE `55000` when a query on a user table cannot use a mirror. For a reporting session that can use PostgreSQL when needed, set `prism.require_mirror = off` and `prism.enabled = on`. [Session modes and fallback](query-routing.en.md)

Cost-based selection is experimental and defaults to `off`. The demo uses required mirror mode so that the plan and CDC check both exercise the mirror. [Experimental cost-based routing](query-routing.en.md#choose-a-path-by-estimated-cost-experimental)

## 4. Observe an update

```sql
UPDATE prism_demo.orders SET amount = 25 WHERE id = 2;
SELECT pg_current_wal_insert_lsn() AS commit_lsn
\gset

SELECT prism.wait_until_applied(:'commit_lsn'::pg_lsn, 10000) AS caught_up;
```

After `caught_up` returns `t`, read the new total with the captured WAL position as the freshness floor.

```sql
SELECT set_config('prism.min_lsn', :'commit_lsn', false);
SELECT sum(amount) AS total FROM prism_demo.orders;
RESET prism.min_lsn;
RESET prism.require_mirror;
```

The total is `65`. If the wait returns `f`, inspect the mirror status before proceeding. For applications, capture the WAL position after commit on the primary and pass it to the reporting connection for the same database. [Read after commit](query-routing.en.md#read-after-commit)

## 5. Stop the demo

### Temporary cluster

Exit `psql` with `\q`. Stop the disposable cluster and remove the directory created in step 1.

```sh
"$pg_bin/pg_ctl" -D "$demo/data" -m fast -w stop &&
  rm -rf -- "$demo"
```

### Existing server

On an existing server, remove just the demo registration and schema. [Mirror lifecycle and operations](operations.en.md)

```sql
SELECT prism.drop_mirror('prism_demo.orders'::regclass);
DROP TABLE prism_demo.orders;
DROP SCHEMA prism_demo;
```
