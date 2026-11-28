# PostgreSQL and Prism query benchmarks

[中文](benchmark-plan.md)

The benchmark series covers a synthetic single table, ClickBench, and TPC-H. Completed runs cover three narrow table sizes, two 35-column table sizes, ClickBench at 1, 10, and 50 million rows, and TPC-H at SF 0.1, 1, and 3. The one-million-row narrow table has a two- and ten-thread comparison. Preparation included a TPC-H SF 0.01 routing and correctness check and an in-process DuckDB AVG microbenchmark.

## Workload sizes

| Workload | First tier | Additional tiers | Data and queries |
| --- | --- | --- | --- |
| Synthetic single table | 1 million rows | 10 and 100 million rows, with 1 and 10 million for the wide table | A three-column table for row scaling and a 35-column fact table for width and projection coverage |
| ClickBench | 1 Parquet shard, about 1 million rows | 5, 10, 50, and 100 shards, up to the official 99,997,497-row dataset | The official 105 columns and 43 PostgreSQL queries |
| TPC-H | SF 0.1, about 600,000 `lineitem` rows | SF 1 and 3, about 6 and 18 million `lineitem` rows | Eight original tables, coverage of all 22 queries, and join aggregates for mirror inspection |

Verify results, routing, and cleanup at the smallest tier. Use runtime and peak space at each tier to decide whether to scale. Each dataset and tier gets a separate temporary cluster, with only one tier retained at a time. The table gives planned or estimated sizes. Record the row counts verified after import. [TPC-H specification and SF 1 cardinalities](https://www.tpc.org/tpc_documents_current_versions/pdf/tpc-h_v3.0.0.pdf)

## Environment and comparison

The test host is an Apple M1 Max with 10 cores and 32 GiB RAM. It has source-built PostgreSQL 19.0 and the DuckDB 2.0.1 CLI. Use a build with the Quack dynamic port fix at `51efe0d` and wide table support. Record the actual binaries, build options, Git revision, and worktree status. Install through PGXS with the packaged Quack and httpfs extensions. [Installation](install.md)

For each tier, both modes query the same database and Heap tables on one PostgreSQL 19.0 instance. Disable `duckdb.force_execution` for both modes. Use persistent connections with the same role, session settings, and SQL. Use UTF-8, C collation, and the same time zone and date style in both sessions. Run one query at a time. For PostgreSQL, record actual parallel worker counts under the native optimizer and default parallel settings. With the default `prism.duckdb_threads`, DuckDB chooses its thread count. The single-table runner accepts `--duckdb-threads` and records the worker's actual setting. Specify `--duckdb-threads 2` to reproduce the original thread budget. [Query routing](query-routing.en.md) · [DuckDB thread count](operations.en.md#duckdb-thread-count)

| Mode | Session settings | Plan check |
| --- | --- | --- |
| Native PostgreSQL | `prism.enabled = off`, `prism.require_mirror = off` | Native plan |
| Prism | `prism.enabled = on`, `prism.require_mirror = on` | JSON shows `Custom Plan Provider` set to `PrismMirrorScan` and `Execution` set to `Shared DuckDB via pg_duckdb and Quack` |

1. Load data, create primary keys, and run `ANALYZE` before calling `prism.create_mirror()`. Register multiple tables in one transaction. Wait for every participating table's `prism.status.state` to become `ready`. Use `prism.wait_until_applied()` to verify that the mirrors cover the post-import WAL position. Keep data static during timing and record initial build and query durations.
2. Before timing, validate results and run `EXPLAIN (FORMAT JSON)` in both modes. For unsupported queries, record the SQLSTATE, reason, and native duration. Record errors, mismatches, and successful mirror executions separately. Calculate speedups for queries that used mirrors and passed result validation.
3. Compare column descriptions and row values. Fully ordered results are compared row by row, and complete unordered results as multisets. For top-N with ties, validate the boundary and tied rows under SQL semantics. If an unordered `LIMIT` or ambiguous top-N prevents validation, run a separate check with the same deterministic ordering in both modes and mark the original statement as unvalidated.
4. Reuse one backend per mode and warm each twice. Alternate between PostgreSQL then Prism and Prism then PostgreSQL. Take seven sample pairs for the single-table workload and three each for ClickBench and TPC-H. Time from sending ordinary SQL until the client has read the full result. Report individual times, median, and range. Measure the first mirror query in a separate fresh backend. Keep natural OS cache state.
5. Use `EXPLAIN (ANALYZE, FORMAT JSON)` for representative differences and collect the PostgreSQL plan and DuckDB operator times. Compare ordinary SQL client timings, which include the PostgreSQL-to-DuckDB Quack path and result transfer.

Run the examples from the repository root. Set `DUCKDB` to the path of the DuckDB 2.0.1 CLI. For direct Parquet concurrency, also set `DUCKDB_LIBRARY` to the matching shared library.

## Synthetic single table

Run one tier with the [single-table runner](../bench/single_table.py). It requires Python 3.11 or later and PostgreSQL 19 with both extensions installed. By default it checks routing and results. Each invocation creates and removes its own cluster and saves the JSON report at the specified path. [Installation](install.md)

```sh
export PG_BIN=/path/to/pg19/bin

python3 bench/single_table.py --pg-bin "$PG_BIN" --rows 10000 \
  --report results/bench-preparation/single-table-verify.json
```

For timed runs, add `--measure` and use `--rows 1000000` for the first tier. The runner checks routing and results for five queries, then uses two persistent connections for two warmups and seven alternating sample pairs. Its report saves samples, medians, ranges, first mirror-query time on a separate backend, and actual plans for the full scan and group query. Timing starts when SQL is sent and ends when `psql` has read the result and emitted the end marker, including local client communication. The first-query measurement uses the existing worker and natural cache state. Use `--build-manifest` to record provenance. The report also records SHA-256 for installed modules.

By default the runner samples allocated blocks and volume availability every two seconds. It records space at loading, mirror readiness, query validation, and shutdown. It stops a tier if it reaches the budget. Start the next tier after the report confirms cleanup.

Narrow tiers use the same generation formula ordered by primary key, with about 1,024 uniformly distributed groups and the same amount distribution. The primary key is the only index.

```sql
CREATE TABLE bench_events (
    id bigint PRIMARY KEY,
    group_id integer NOT NULL,
    amount integer NOT NULL
);

INSERT INTO bench_events
SELECT id, (id % 1024)::integer, ((id * 48271) % 100000)::integer
FROM generate_series(1::bigint, :'rows'::bigint) AS g(id);

ANALYZE bench_events;
```

```sql
-- Baseline count, which may use DuckDB metadata.
SELECT count(*) FROM bench_events;

-- Full scan reading amount.
SELECT count(*), sum(amount) FROM bench_events;

-- Filter on an unindexed column, matching about 1%.
SELECT count(*), sum(amount) FROM bench_events WHERE group_id < 10;

-- Top 20 groups by total, breaking ties by group key.
SELECT group_id, count(*) AS n, sum(amount) AS total
FROM bench_events
GROUP BY group_id
ORDER BY total DESC, group_id
LIMIT 20;

-- Return exactly 100 rows to compare the primary key and mirror paths.
SELECT id, amount FROM bench_events
WHERE id BETWEEN 500001 AND 500100 ORDER BY id;
```

### 35-column fact table

Use `--wide --rows 1000000` to retain the same row count and original three columns. The runner adds dates, timestamps, string dimensions, a Boolean flag, two fixed-precision amounts, and 16 integer measures. It reuses the five narrow queries to compare few-column reads. It also measures a scan aggregating 18 measures, top 20 groups by date and string dimensions, and all 35 columns for 100 rows in a key range. Wide and narrow tables use separate temporary clusters. The report records actual DDL, generation SQL, and disk usage. [Data and query definitions](../bench/single_table.py) · [Single-table results and charts](benchmarks/single-table.en.md)

## ClickBench

Use upstream commit `b243c0a2064f26b0eaba19af089d1d3f7f25f964`. The tiers use `hits_0`, `hits_{0,20,40,60,80}`, `hits_{0,10,20,30,40,50,60,70,80,90}`, `hits_{0,2,4,…,98}`, or all shards `hits_{0..99}`. Each includes the previous tier. HTTP HEAD checks confirmed availability of all 100 objects. Compressed inputs for 10 shards, 50 shards, and the complete dataset total about 1.31 GiB, 6.74 GiB, and 13.73 GiB. Verify row counts against Parquet and the imported table. [ClickBench data downloads](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/README.md)

Keep all 105 upstream columns. Both modes read the same Heap table. Map upstream `HitColor CHAR` to `VARCHAR(1)` after verifying the source values and keep the original PostgreSQL types for other columns. Append a stable `bigint` key with `shard_number * 1000000000::bigint + file_row_number + 1`. Check logical types, ranges, and date units in Parquet before loading. Stream one shard at a time from the DuckDB CLI into `psql COPY`. [PostgreSQL schema](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/postgresql/create.sql) · [Parquet row number parameter](https://duckdb.org/docs/2.0/data/parquet/overview#parameters)

Check routing for all 43 statements first. Numbering starts at Q0. Q23 uses `SELECT *` and includes the added primary key. Report routing coverage across all 43 original statements and per-query speedups where result validation passes. Record the selected tier and both schema adaptations. [PostgreSQL queries](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/postgresql/queries.sql) · [Current expression routing](query-routing.en.md)

The [ClickBench runner](../bench/clickbench.py) accepts `--shards 1|5|10|50|100`. It checks Parquet types and UTF-8, converts day and second counts from the Unix epoch to PostgreSQL dates and timestamps, and streams CSV into PostgreSQL `COPY`. It removes each temporary shard after successful import. Unordered `LIMIT` and queries with differing order retain their original native timings. Deterministic variants can be checked separately.

```sh
python3 bench/clickbench.py --pg-bin "$PG_BIN" --duckdb "$DUCKDB" --measure \
  --report results/benchmark/clickbench-hits-0.json

python3 bench/clickbench.py --pg-bin "$PG_BIN" --duckdb "$DUCKDB" --shards 10 --measure \
  --report results/benchmark/clickbench-10000000-threads10.json
```

For 50 million rows, use `--shards 50 --max-gib 62`. The temporary-cluster budget includes Heap, indexes, WAL, mirrors, and query spills. The volume free space floor remains 64 GiB. Pass `--source-dir` to reuse downloaded shards between paths. Account for that directory in volume usage and remove it after both runs.

In the initial tier, 39 of 43 original queries used mirrors and 27 passed unmodified result validation. Four fell back to PostgreSQL. Eleven ordered queries returned different rows or ordering, and one used an unordered `LIMIT`. The median speedup across the 27 comparable queries was 15.0×. The temporary cluster was removed. These results predate the expression-routing changes in the later runs.

### DuckDB directly over Parquet

Run the [direct Parquet runner](../bench/clickbench_parquet.py) separately on the same host. It uses a `read_parquet` view exposing the same columns, temporal types, UTF-8 text, and added key. It runs the same 43 SQL statements with two warmups and three timed runs. It records shard and result SHA-256 hashes, actual thread count, and query errors. Check DuckDB native AVG precision and incompletely ordered output separately.

```sh
python3 bench/clickbench_parquet.py --duckdb "$DUCKDB" --shards 10 --threads 10 \
  --report results/benchmark/clickbench-parquet-10000000-threads10.json
```

Use `--shards 100` for the complete dataset. All input shards are needed during the run. The script puts DuckDB spill files in the temporary directory and removes them and its temporary inputs after the run, retaining the JSON report.

### Shared-instance concurrency at 10 million rows

The [concurrency runner](../bench/clickbench_concurrency.py) tests both paths over the same 10 million rows. Prism clients use separate PostgreSQL connections in required mirror mode. The direct Parquet path uses the DuckDB C API to open multiple connections to one database instance. Each path uses ten DuckDB threads. The default client counts are 1, 4, 8, and 16, each issuing queries continuously for 30 seconds before waiting for in-flight queries.

Clients cycle through seven queries including deduplication, grouping, regex, string filtering, wide aggregation, and time-window filtering. Top-N queries use deterministic order. The runner compares each result hash with that path's serial reference and reports completed requests, errors, mismatches, throughput, and P95 and P99 latency. Prism also checks mirror state and worker PID before and after.

```sh
python3 bench/clickbench_concurrency.py prism --pg-bin "$PG_BIN" --duckdb "$DUCKDB" \
  --report results/benchmark/clickbench-prism-concurrency-10000000-threads10.json

python3 bench/clickbench_concurrency.py parquet --duckdb "$DUCKDB" \
  --duckdb-library "$DUCKDB_LIBRARY" \
  --report results/benchmark/clickbench-parquet-concurrency-10000000-threads10.json
```

### Results at 10 and 50 million rows

The [ClickBench report](benchmarks/clickbench.en.md) includes query timings, import and storage costs, and concurrency at 10 million rows.

With PostgreSQL 19.0 and DuckDB 2.0.1, all 43 original statements used mirrors at both sizes. Unmodified PostgreSQL and Prism results matched for 33 queries at 10 million rows and 34 at 50 million. The remaining queries matched after adding tie-breakers. Across both sizes, the same 26 original statements matched on all three paths. The table sums their median query durations.

| Rows | Native PostgreSQL | Prism | DuckDB over Parquet |
| --- | ---: | ---: | ---: |
| 10,000,000 | 48.02 s | 0.860 s | 1.684 s |
| 50,000,000 | 371.98 s | 3.452 s | 5.962 s |

At 50 million rows, COPY took 770.75 seconds and the mirrors took 300.96 seconds from registration to ready. Observed temporary-cluster usage peaked at 51.89 GiB. Shared Parquet shards added 6.74 GiB. Time Machine ran and created APFS snapshots during the run. Absolute timings include that host load. Shards, clusters, and temporary builds were removed.

## TPC-H

Use the pinned `dbgen` and queries from DuckDB 2.0.1's `tpch` extension at source commit `8d78114e90a53823803660bf821f6073ac87da8c`. Generate each scale in a separate temporary directory, load all eight tables into PostgreSQL Heap, then register them with one Prism worker. Preserve the TPC-H primary key relationships, including `partsupp (ps_partkey, ps_suppkey)` and `lineitem (l_orderkey, l_linenumber)`. Use `DATE`, `NUMERIC(15,2)`, and `VARCHAR` for dates, exact decimals, and strings. Use 22 upstream statements with fixed substitution parameters. [DuckDB TPC-H extension](https://duckdb.org/docs/2.0/core_extensions/tpch)

Set `PG_DUCKDB_SOURCE` to the installed adapter’s source checkout with its DuckDB submodule, and `TPCH_EXTENSION` to the path of the compatible `tpch.duckdb_extension` file.

The [TPC-H runner](../bench/tpch.py) defaults to the pg_duckdb benchmark schema with primary keys, foreign keys, and secondary indexes. Use `--pk-only` for a primary-key-only schema. The runner loads each table with COPY and removes its CSV as soon as it finishes. It records snapshot rows, index size, the time to ready, and temporary directory peak size. It validates all 22 queries in required mirror mode, then uses two warmups and three pairs of end-to-end timings. PostgreSQL and Prism alternate in the same cluster. [Upstream benchmark schema](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/scripts/tpch/schemas/create-schema.sql)

```sh
python3 bench/tpch.py --pg-bin "$PG_BIN" --duckdb "$DUCKDB" \
  --upstream "$PG_DUCKDB_SOURCE" --tpch-extension "$TPCH_EXTENSION" \
  --scale-factor 0.1 --measure --report results/benchmark/tpch-sf0.1-threads10.json
```

The functional SF 0.01 regression used all eight tables and 60,175 `lineitem` rows. All 22 queries used mirrors in required mode and matched PostgreSQL row by row. Q17 and Q22 pushed average filters to DuckDB using `SUM/COUNT` and exact division. The test also inserted rows that give Q17 a non-null result and compared after CDC caught up. Timed runs started at SF 0.1 and verified routing and results at each scale. These simpler join aggregates help inspect mirror behavior. [Small TPC-H regression](../test/tpch.py)

```sql
SELECT o.o_orderpriority, count(*) AS n
FROM orders AS o JOIN lineitem AS l ON o.o_orderkey = l.l_orderkey
GROUP BY o.o_orderpriority ORDER BY o.o_orderpriority;

SELECT n.n_name, count(*) AS n_lines
FROM lineitem AS l
JOIN orders AS o ON l.l_orderkey = o.o_orderkey
JOIN customer AS c ON o.o_custkey = c.c_custkey
JOIN nation AS n ON c.c_nationkey = n.n_nationkey
GROUP BY n.n_name ORDER BY n.n_name;
```

### SF 0.1, 1, and 3 results

All three scales used source-built PostgreSQL 19.0 and Prism with ten DuckDB threads. All 22 original statements used mirrors and matched PostgreSQL at each scale. The table sums medians from three samples per query.

| SF | `lineitem` rows | Native PostgreSQL | Prism | PG / Prism | Temporary directory peak |
| --- | ---: | ---: | ---: | ---: | ---: |
| 0.1 | 600,572 | 0.635 s | 0.225 s | 2.82× | 0.92 GiB |
| 1 | 6,001,215 | 9.815 s | 0.475 s | 20.67× | 3.63 GiB |
| 3 | 17,996,609 | 27.382 s | 0.880 s | 31.11× | 8.82 GiB |

At SF 3, PostgreSQL tables and indexes occupied 5.47 GiB and DuckDB mirrors 1.58 GiB. COPY took 1,125.06 seconds across all tables. Mirrors reached ready in 42.55 seconds after registration. Q17 returned a non-null exact result and Q22 seven rows, both matching PostgreSQL. Q11 returned zero rows on both paths with the fixed SF 3 parameters. Time Machine ran on the host during testing.

Raw JSON reports are in the local `results/benchmark/` directory as `tpch-sf0.1-threads10.json`, `tpch-sf1-threads10.json`, and `tpch-sf3-threads10.json`. CSV files, PostgreSQL clusters, and DuckDB mirrors were removed for all three scales.

## Experimental automatic routing

Both the ClickBench and TPC-H runners accept `--auto-route`. They rotate among native PostgreSQL, required mirror execution, and automatic routing on the same data and cluster. The runners enable `prism.cost_based_routing` in the automatic test session. The server default is `off`. The reports record actual routes, samples for all three modes, result checks, and material misroutes. The flag includes timing. [Per-query results and calibration](benchmarks/auto-routing.en.md)

## AVG microbenchmark

The microbenchmark used DuckDB 2.0.1 with two threads on an Apple M1 Max. An in-memory table contained two million `DECIMAL(15,2)` values, with row `i` set to `((i * 48271) % 40001 - 20000) * 0.01`. Grouping used `i % 1024` and `i % 100000`, with a threshold of `0.12345`. All three implementations returned the same matching groups. Each query warmed up twice, then ran 12 times in alternating order using the same prepared statement. Timing includes execution and result reads.

| Workload | Native `AVG` cast to `DECIMAL` | Original `SUM/COUNT` with exact division | `prism_pg_avg` |
| --- | ---: | ---: | ---: |
| Whole-table aggregate | 0.830 ms | 0.798 ms | 1.285 ms |
| 1,024 groups with `HAVING` | 4.988 ms | 4.382 ms | 4.112 ms |
| 100,000 groups with `HAVING` | 14.270 ms | 21.580 ms | 16.311 ms |

The table reports medians. In a follow-up using chunked division, the 100,000-group workload took 16.500 ms with `SUM/COUNT` and 17.034 ms with `prism_pg_avg`. Current routing uses `SUM/COUNT` with exact division. [AVG execution semantics](query-routing.en.md#pg_duckdb-integration)

## Disk budget and cleanup

During preparation, `df -h` showed the repository and `/tmp` on the same APFS data volume with about 144 GiB available. Start with **32 GiB per tier and 64 GiB free on the volume**. Include PGDATA, Heap and indexes, PostgreSQL WAL, DuckDB files and WAL, input, and temporary files. Monitor downloads, imports, mirror initialization, and timing. Stop and clean up if a threshold is reached. Use the observed peaks of smaller tiers to decide whether to scale.

1. Create a separate directory for each tier. Put PGDATA, sockets, the default `<PGDATA>.pg_prism`, input, DuckDB temporary files, and logs within it. Reuse installed binaries and extensions. If the TPC-H generator needs to install `tpch`, use that tier's `extension_directory`.
2. Record peak directory usage with `du` and sampled allocation. Use `pg_total_relation_size()` for Heap and indexes, and `prism.disk_usage` and `prism.table_disk_usage` for DuckDB files and per-table estimates. Keep results, plans, versions, input provenance, actual row counts, and error summaries outside the tier directory.
3. Close clients and stop the cluster with `pg_ctl -D <PGDATA> -m fast -w stop`. Verify that the directory's postmaster and workers exited, then remove the directory. Use the same cleanup on success, failure, interruption, and budget overflow.
4. Confirm the temporary path is gone. Record `df` before and after cleanup. Report sampled directory usage and the change in APFS volume availability separately. Verify cleanup before beginning another tier.
