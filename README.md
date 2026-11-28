# pg_prism

[简体中文](README.zh.md)

**pg_prism brings DuckDB columnar analytics to existing PostgreSQL Heap tables.** Eligible reports use the same PostgreSQL connection, table names, and SQL. Business transactions read and write the original Heap tables.

Each database with registered mirrors has a background worker that builds a consistent Heap snapshot and batches changes from a persistent logical replication slot. The mirrors share a single DuckDB instance and a loopback Quack service. Physical standbys discover registrations through WAL replay and build their own local mirrors.

## Install

CI builds and tests pg_prism with **PostgreSQL 18.7 and 19.0**, **DuckDB 2.0.1**, and **pg_duckdb 1.2.2** with the Prism adapter. The packages target Darwin arm64 and Linux amd64 and arm64. Both modules share one private DuckDB library, and the packages include signed Quack and httpfs extensions. Set `wal_level = logical` on PostgreSQL 18 before registering mirrors. [Installation](docs/install.md#build-and-install) · [CI packages](docs/install.md#build-and-install-a-ci-package)

## Quickstart

The [quick start](docs/quickstart.md) shows how to register an existing table, route a reporting query, and tell when the mirror is ready. On an instance with both libraries preloaded, register an existing `orders` table in its database.

```sql
CREATE EXTENSION pg_prism CASCADE;
SELECT prism.create_mirror('orders');
SELECT source, state, reason FROM prism.status;
```

Once the mirror is `ready`, enable routing for the reporting session.

```sql
SET prism.enabled = on;
EXPLAIN (ANALYZE, COSTS OFF) SELECT sum(amount) FROM orders;
```

A routed plan shows `PrismMirrorScan` and `Execution: Shared DuckDB via pg_duckdb and Quack`. Use `prism.require_mirror = on` when the session requires mirror execution. Cost-based selection between PostgreSQL and the mirror is experimental. It defaults to `off` and can be enabled for a reporting session with `SET prism.cost_based_routing = on`. [Query routing](docs/query-routing.en.md)

## Feature comparison

| Feature | **pg_prism** | pg_duckdb<br>Heap | pg_duckdb<br>Parquet | pg_ducklake | pg_mooncake | Citus Columnar | ClickHouse<br>+ ClickPipes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Keep the original Heap table for reads and writes | **✓** | ✓ | ✓ | ✓ | ✓ | ✗ | ✓ |
| Reuse existing PostgreSQL table names and reporting SQL | **✓** | ✓ | ✗ | ✗ | ✗ | ✓ | ✗ |
| Automatically sync Heap changes to a columnar copy | **✓** | ✗ | Extra setup | Extra setup | ✓ | ✗ | ✓ |
| Run without a separate analytics database | **✓** | ✓ | ✓ | ✓ | ✓ | ✓ | ✗ |

✓ marks a supported feature. ✗ marks a feature absent from the setup. **Extra setup** means adding a component or data pipeline.

Prism routes eligible read-only queries. The pg_duckdb Heap path reads the source table directly. Parquet needs a separate export pipeline to pick up source changes, and pg_ducklake can sync through pg_duckpipe. Citus can reuse reporting SQL after storage conversion, with append-only writes to the resulting columnar table. [pg_duckdb Heap](https://github.com/duckdb/pg_duckdb#querying-your-existing-postgresql-data) · [pg_duckdb Parquet](https://github.com/duckdb/pg_duckdb#querying-external-data-your-first-data-lake-query) · [pg_ducklake](https://github.com/relytcloud/pg_ducklake#key-features) · [pg_duckpipe](https://github.com/relytcloud/pg_duckpipe) · [pg_mooncake](https://github.com/Mooncake-Labs/pg_mooncake#quick-start) · [Citus Columnar](https://docs.citusdata.com/en/v13.0/admin_guide/table_management.html#columnar-storage) · [ClickPipes](https://clickhouse.com/docs/integrations/clickpipes/postgres)

- **Enable it per database.** After installation and preload, register tables with SQL and enable routing in reporting sessions. PostgreSQL starts the worker and its local DuckDB instance. [Quick start](docs/quickstart.md)
- **Keep mirror apply off the commit path.** PostgreSQL commits without waiting for DuckDB. Logical decoding can increase WAL volume, and background sync uses CPU and I/O. In a single-writer test with 10 ms idle polling, median commit-to-mirror latency was **8–9 ms** for single-row changes. Reports that need a specific commit can wait for its WAL position. [CDC measurements](docs/benchmark-plan.en.md#cdc-latency-sample) · [Read after commit](docs/query-routing.en.md#read-after-commit)
- **Run scans and aggregates on DuckDB storage.** In the 50-million-row ClickBench run, the sum of median latencies for the same 26 result-validated queries was **3.45 s** through Prism, **5.96 s** for DuckDB reading Parquet directly, and **371.98 s** on PostgreSQL Heap. Prism uses its local DuckDB files in this comparison. [ClickBench results](docs/benchmarks/clickbench.en.md#query-performance)

## What it supports

- Permanent, standalone Heap tables in UTF-8 databases with supported column types and a primary key. Integer, UUID and string keys support single-column and composite forms.
- Asynchronous replication of committed inserts, updates, deletes and truncation, with persistent WAL progress and per-table schema synchronization.
- Analytical queries with supported filters, joins, aggregates, CTEs, window functions and bound parameters. Original PostgreSQL table and column privileges still apply.
- Online activation per database, local builds on physical standbys, mirror and disk usage views, per-table rebuilds and configurable WAL retention.

## Status and limits

Use `prism.status` for per-table readiness and `prism.node_status` for worker health and retained WAL. The default Prism slot limit is 10 GB. A worker exceeding that limit pauses and releases its slot. [Monitoring and recovery](docs/operations.en.md)

PostgreSQL serves writes, transaction-sensitive reads and queries that need row-level security. Mirror routing is opt-in and reads asynchronously applied data. [Application semantics](docs/query-routing.en.md) · [Mirror operations](docs/operations.en.md)

## Documentation

| Topic | English | 中文 |
| --- | --- | --- |
| First mirror and reporting query | [Quick start](docs/quickstart.md) | [快速开始](docs/quickstart.zh.md) |
| Build and installation | [Install](docs/install.md) | [安装](docs/install.zh.md) |
| Session settings, freshness and EXPLAIN | [Query routing](docs/query-routing.en.md) | [查询路由](docs/query-routing.md) |
| Monitoring, recovery and standby setup | [Operations](docs/operations.en.md) | [镜像运维](docs/operations.md) |
| Workloads, commands and results | [Benchmark plan](docs/benchmark-plan.en.md) | [基准实验](docs/benchmark-plan.md) |
| Single tables up to 100M rows | [Benchmark report](docs/benchmarks/single-table.en.md) | [基准报告](docs/benchmarks/single-table.zh.md) |
| ClickBench at 10M and 50M rows | [Benchmark report](docs/benchmarks/clickbench.en.md) | [基准报告](docs/benchmarks/clickbench.zh.md) |
| TPC-H through SF 3 | [Benchmark results](docs/benchmark-plan.en.md#sf-01-1-and-3-results) | [实测结果](docs/benchmark-plan.md#sf-0113-实测) |
| Experimental automatic routing on ClickBench and TPC-H | [Per-query timings](docs/benchmarks/auto-routing.en.md) | [逐条计时](docs/benchmarks/auto-routing.zh.md) |
| Snapshot initialization experiment | [Scanner experiment](docs/initialization-postgres-experiment.en.md) | [Scanner 实验](docs/initialization-postgres-experiment.md) |
| Upstream integration experiments | [Research notes](docs/mirror-upstream-notes.en.md) | [集成实验](docs/mirror-upstream-notes.md) |

## Project

The original pg_prism code is available under the PostgreSQL License. [License](LICENSE) · [Third-party notices](THIRD_PARTY_NOTICES.md) · [Changelog](CHANGELOG.md) · [Security policy](SECURITY.md)
