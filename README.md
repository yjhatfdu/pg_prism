# pg_prism

pg_prism is a PostgreSQL extension that maintains local DuckDB mirrors of ordinary Heap tables. PostgreSQL handles transactions and remains the source of truth. Applications can route supported analytical `SELECT` queries to the mirrors through their existing PostgreSQL connections.

For each PostgreSQL database with registered mirrors, a background worker takes a consistent Heap snapshot, decodes local WAL through a persistent logical replication slot, and applies committed changes to DuckDB in batches. Mirrors within a database share one DuckDB instance and one loopback Quack service. Physical replicas discover mirror registrations through WAL replay and build their own local mirrors.

## What it supports

- Online activation of additional databases through SQL, with independent CDC and query routing per database.
- Asynchronous replication of inserts, updates, deletes, and truncation, with persistent WAL progress across restart.
- Single-column and composite primary keys using integers, UUIDs, `text`, and `varchar`.
- Query routing for supported filters, joins, aggregates, CTEs, window functions, and bound parameters.
- PostgreSQL fallback, strict mirror-only execution, and optional WAL freshness requirements.
- Per-table status, disk usage and rebuilds, node-local recovery, and a configurable WAL retention limit.

## Install

The current build targets **PostgreSQL 19** with server headers and PGXS. It uses [DuckDB 2.0.1](https://github.com/duckdb/duckdb/releases/tag/v2.0.1) as a shared library and [pg_duckdb 1.2.2](https://github.com/duckdb/pg_duckdb/releases/tag/v1.2.2) built against the same library. Apply the [Prism adapter](patches/pg_duckdb-prism-executor.patch) to pg_duckdb for transparent SQL routing. See the [installation guide](docs/install.md) for the dependency build and upgrade steps.

From this repository, build and install against the PostgreSQL instance that will load the extension.

```sh
export PG_CONFIG=/path/to/postgresql/bin/pg_config
export DUCKDB_INCLUDEDIR=/path/to/duckdb/include
export DUCKDB_LIBDIR=/path/to/duckdb/lib

make
make install
```

The build stages the signed Quack and httpfs plugins for the target DuckDB platform. `make install` installs both alongside the PostgreSQL extension files. The worker and the routing adapter load them from disk. Package builders can supply existing signed files with `DUCKDB_BUNDLE_DIR` and stage the installation with PGXS `DESTDIR`.

## Quickstart

Preload both libraries once at PostgreSQL startup, preserving any libraries already configured.

```conf
shared_preload_libraries = 'pg_duckdb,pg_prism'
```

In pg_prism 0.1.8, the default setup uses PostgreSQL 19's built-in `wal_level = replica` and `output_plugin_libraries` settings. Connect to a UTF-8 database as a PostgreSQL superuser. The first committed mirror registration starts its worker. Repeat the SQL in any additional database while PostgreSQL is running.

```sql
CREATE EXTENSION pg_prism CASCADE;

CREATE TABLE orders (
    id bigint PRIMARY KEY,
    amount bigint NOT NULL
);

INSERT INTO orders VALUES (1, 10), (2, 20);
SELECT prism.create_mirror('orders');
SELECT source, state, reason FROM prism.status;
```

Check `prism.status` until the mirror is `ready`, then enable routing in the reporting session. `EXPLAIN ANALYZE` reports the path used for the query.

```sql
SET prism.enabled = on;

EXPLAIN (ANALYZE, COSTS OFF)
SELECT sum(amount) FROM orders WHERE id >= 1;
```

A routed query reports `Execution: Shared DuckDB via pg_duckdb and Quack` under `PrismMirrorScan`. The same node includes the DuckDB operator tree. Text plans follow PostgreSQL's indentation and `FORMAT JSON` returns structured operators. `EXPLAIN ANALYZE` gets DuckDB's profile from one remote execution. The [query-routing guide](docs/query-routing.md) covers bound parameters, role setup, connection pools, strict mode, and reads after a commit.

## Status and limits

`prism.status` reports per-table progress. `prism.node_status` reports worker health and WAL retention. `prism.disk_usage` reports local DuckDB file usage and `prism.table_disk_usage` estimates checkpointed data bytes per mirror. If retained WAL exceeds `prism.max_slot_wal_keep_size`, the worker pauses and releases its slot. An administrator can resume the affected node with `prism.resume_mirrors()`. See [mirror operations](docs/operations.md) for rebuild, recovery, and standby procedures.

Each database activated through SQL has its own worker, logical slot, files, and automatically assigned Quack port. The mirror directory defaults to a sibling of PGDATA named `<PGDATA>.pg_prism`. See [database activation and defaults](docs/install.md#activate-databases-through-sql) for installation and storage details.

Prism mirrors UTF-8, permanent standalone Heap tables with a supported primary key and column types. Partitioned tables and tables with row-level security fall outside the mirror scope. Writes and transaction-sensitive reads use PostgreSQL.

pg_prism is under active development. The [supported query shapes and fallback rules](docs/query-routing.md) describe the tested routing surface.
