# Prism Single Table Query Benchmark

2026-11-27 · [简体中文](single-table.zh.md)

On the new **10 million row, 35 column** table, the full scan aggregation of 18 measures took **779.87 ms** on native PostgreSQL and **20.70 ms** on Prism, a **37.7×** latency ratio. The DuckDB mirror added **750.5 MiB**, equivalent to **26.3%** of the PostgreSQL table and indexes.

## Scaling row count on the narrow table

The narrow table has a `bigint` primary key and two `integer` columns. All three tiers use the same data generation formula and five SQL statements. Each cell shows the **native PG / Prism** median client latency in ms.

| Query | 1M rows / 3 columns | 10M rows / 3 columns | 100M rows / 3 columns |
| --- | ---: | ---: | ---: |
| Count all rows | 11.44 / 3.83 | 85.20 / 3.93 | 812.68 / 4.08 |
| Full scan count and sum | 15.71 / 4.17 | 122.73 / 5.36 | 1,175.23 / 15.86 |
| Filtered aggregate | 15.30 / 4.66 | 108.83 / 7.03 | 1,031.06 / 31.46 |
| Grouped top 20 | 31.05 / 5.77 | 273.12 / 11.30 | 2,667.72 / 67.66 |
| 100 rows by primary key | 0.152 / 4.05 | 0.151 / 3.58 | 0.179 / 3.87 |

![Full scan count and sum and grouped top 20 latency from 1M to 100M rows](figures/single-table/scale-en.png)

Figure 1 uses logarithmic scales on both axes. At 100 million rows the count and sum query showed a **74.1×** latency ratio. The actual plan confirms DuckDB scanned all 100 million values of `amount`. Standalone `COUNT(*)` obtained the count using `COLUMN_DATA_SCAN`. Native PG used an index scan for the primary key range and returned the rows with lower latency.

## The 35 column fact table

The wide table preserves the same values in the three original columns and adds dates, timestamps, text dimensions, a Boolean flag, two fixed precision amounts, and 16 integer measures. Both tiers ran the five original queries and three wide table queries. Each cell shows **native PG / Prism** in ms.

| Query | 1M rows / 35 columns | 10M rows / 35 columns |
| --- | ---: | ---: |
| Count all rows | 21.68 / 4.44 | 178.00 / 4.03 |
| Full scan count and sum | 42.65 / 4.02 | 318.85 / 5.15 |
| Filtered aggregate | 36.78 / 4.62 | 280.00 / 6.97 |
| Grouped top 20 | 52.33 / 5.66 | 439.27 / 11.14 |
| 100 rows by primary key | 0.166 / 3.62 | 0.260 / 4.61 |
| Aggregate 18 measures | 84.49 / 7.29 | 779.87 / 20.70 |
| Group by date and text dimensions | 58.16 / 7.82 | 506.67 / 21.40 |
| 100 rows by primary key, all columns | 0.530 / 6.25 | 0.576 / 6.26 |

![Count and sum and grouped top 20 on 3-column and 35-column tables at a fixed 10M rows](figures/single-table/width-en.png)

The two panels in Figure 2 use individual latency scales. At a fixed 10 million rows, widening the table increased the native PG count and sum median from **122.73 ms** to **318.85 ms**. Prism recorded **5.36 ms** and **5.15 ms**, respectively. Both DuckDB plans scanned only `amount`.

On the 10 million row wide table, the 18 measure aggregation recorded **16.60 ms** of internal DuckDB execution time. Grouping by date and text dimensions showed a **23.7×** client latency ratio. Returning all 35 columns for 100 rows by primary key took **0.576 ms** on native PG and **6.26 ms** on Prism.

## DuckDB thread comparison

Two independent runs of the 1 million row narrow table used 2 and 10 DuckDB threads. The grouped top 20 median went from **7.57 ms** to **5.77 ms**, while internal DuckDB time in the profile went from **3.03 ms** to **1.76 ms**.

![Median latency reduction and measured endpoints for five queries at 2 and 10 threads](figures/single-table/threads-en.png)

Figure 3 shows each query's latency reduction and the measured medians. DuckDB's `threads` setting applies to the shared instance. Each query's actual parallelism depends on its execution plan and runtime conditions.

## Storage overhead

The PostgreSQL table and indexes for the 10 million row wide tier occupied **2.78 GiB**. Adding the mirror files brought the combined total to **3.52 GiB**. The peak sampled scratch directory use was **4.56 GiB**, and the mirror was ready after **22.07 seconds**.

| Tier | PG table + indexes (MiB) | DuckDB files (MiB) | DuckDB allocated (MiB) | Mirror overhead | Combined (MiB) | Peak scratch (GiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1M rows / 3 columns | 63.7 | 3.8 | 3.8 | 5.9% | 67.5 | 0.24 |
| 10M rows / 3 columns | 636.7 | 114.5 | 128.3 | 18.0% | 751.2 | 1.79 |
| 100M rows / 3 columns | 6,366.3 | 1,139.5 | 1,152.3 | 17.9% | 7,505.8 | 8.97 |
| 1M rows / 35 columns | 285.1 | 67.3 | 80.6 | 23.6% | 352.4 | 0.75 |
| 10M rows / 35 columns | 2,850.5 | 750.5 | 752.5 | 26.3% | 3,601.0 | 4.56 |

![DuckDB mirror file overhead relative to the PostgreSQL table and indexes for all five 10-thread tiers](figures/single-table/storage-en.png)

In Figure 4, the PostgreSQL table and indexes form the denominator. **DuckDB files** sums the logical lengths of the main file, DuckDB WAL, and temporary files once the mirror was ready. **DuckDB allocated** uses the filesystem's allocated block count. **Combined** adds the PostgreSQL table and indexes to the logical DuckDB file size. **Peak scratch** also includes PostgreSQL WAL, cluster metadata, and import temporary files. It is the largest sample recorded at two second intervals and stage boundaries. Every temporary cluster was shut down and removed.

## Method and raw results

Reproduction commands are in the [benchmark guide](../benchmark-plan.en.md#synthetic-single-table).

The host was an Apple M1 Max with 10 logical cores and 32 GiB of RAM. It ran source-built PostgreSQL 19.0, DuckDB 2.0.1, and pg_duckdb 1.2.2. The 10 thread tiers used Prism with configurable thread counts, based on commit `ff6049c`. The JSON reports record full build identifiers.

Each tier used a dedicated temporary cluster. Two persistent connections to the same logical database ran native PG and strict Prism routing. Each query passed route and row-by-row result checks, followed by two warmups per engine and seven alternating pairs. Client latency covers the interval from sending the SQL to `psql` receiving the full result. The measured workload uses synthetic data, one query at a time, and a naturally warmed cache. Representative native PG aggregation profiles show two parallel workers.

The [single table benchmark runner](../../bench/single_table.py) supports `--wide` and `--duckdb-threads`. The following JSON files in the local `results/benchmark/` directory contain the SQL, individual samples, plans, build identifiers, and cleanup status.

- 1M rows, 3 columns, 2 threads (`single-table-1000000.json`)
- 1M rows / 3 columns, 10 threads (`single-table-1000000-threads10.json`)
- 10M rows / 3 columns, 10 threads (`single-table-10000000-threads10.json`)
- 100M rows / 3 columns, 10 threads (`single-table-100000000-threads10.json`)
- 1M rows / 35 columns, 10 threads (`single-table-1000000-wide-threads10.json`)
- 10M rows / 35 columns, 10 threads (`single-table-10000000-wide-threads10.json`)
