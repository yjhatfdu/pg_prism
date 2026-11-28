# Quick start

[中文](quickstart.zh.md) · [Project overview](../README.md)

Use pg_prism for reports and dashboards that scan, join, and aggregate PostgreSQL tables. Writes stay in PostgreSQL. Prism applies committed changes asynchronously to DuckDB mirrors, and reports use the same PostgreSQL connection and SQL.

## Mirror a table

Start with a server that has both modules preloaded. PostgreSQL 18 also needs `wal_level = logical`. Connect as a superuser to the database containing the table. This example uses an existing Heap table `public.orders` with a primary key and a numeric `amount` column. [Install and enable pg_prism](install.md#enable-in-postgresql)

```sql
CREATE EXTENSION IF NOT EXISTS pg_prism CASCADE;
SELECT prism.create_mirror('public.orders');

SELECT source, state, reason
FROM prism.status
WHERE source = 'public.orders'::regclass;
```

The first snapshot starts after registration commits. Use the mirror when `state` is `ready`.

## Route a report

Enable routing in the reporting session and run the query against the original table name.

```sql
SET prism.enabled = on;
SELECT sum(amount) AS total FROM public.orders;

EXPLAIN (ANALYZE, COSTS OFF)
SELECT sum(amount) FROM public.orders;
```

Look for `PrismMirrorScan` and the DuckDB operator tree. Queries can fall back to PostgreSQL when a mirror is unavailable or the query is ineligible. Set `prism.require_mirror = on` when the session must use a mirror.

## Use Prism from an application

- Enable routing on reporting connections. Use the transaction connection for reads that must see its own writes immediately.
- To read a specific commit through a mirror, pass its WAL position to the reporting connection and wait for it to be applied. [Read after commit](query-routing.en.md#read-after-commit)
- Check `prism.status` for per-table readiness and `prism.node_status` for worker health. [Mirror operations](operations.en.md)
