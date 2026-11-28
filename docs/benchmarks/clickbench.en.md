# pg_prism ClickBench benchmark

2026-11-27 · [中文版](clickbench.zh.md)

At **50 million rows**, the same 26 queries totaled **371.98 seconds** on PostgreSQL Heap, **3.452 seconds** on Prism, and **5.962 seconds** on DuckDB over Parquet, using the sum of per-query medians. All **43 original queries** executed through Prism at both 10 million and 50 million rows. Time Machine was running during the 50-million-row PG and Prism timing runs.

## Query performance

Both runs used the same 43 ClickBench PostgreSQL queries, numbered Q00 through Q42. The 10-million-row run used shards `hits_{0,10,…,90}`, and the 50-million-row run used `hits_{0,2,…,98}`. The larger input includes every shard from the smaller input. Each shard's SHA-256 matched between the two runners. [ClickBench dataset](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/README.md#data-loading) · [Pinned PostgreSQL queries](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/postgresql/queries.sql)

Figure 1 and the table use the same 26 queries whose original result fingerprints matched across all three paths at both sizes. Each value sums the median of three timed runs for each query.

| Rows | PostgreSQL Heap | Prism | DuckDB over Parquet | PG / Prism |
| --- | ---: | ---: | ---: | ---: |
| 10 million | 48.02 s | 0.860 s | 1.684 s | 55.9× |
| 50 million | 371.98 s | 3.452 s | 5.962 s | 107.8× |

![Sum of medians for the same 26 queries at both data sizes, with a logarithmic time axis](figures/clickbench/query-timing.en.png)

Figure 1. As the row count grew by a factor of five, the sum of medians for these queries grew by 7.75×, 4.02×, and 3.54×, respectively. For all 43 queries, the DuckDB-over-Parquet sums were 4.16 and 16.44 seconds.

At 50 million rows, Q20 counts URLs matching a substring and took **7,114.90 ms / 462.10 ms / 525.91 ms** in table order. Q04 counts distinct user IDs and took **20,816.85 ms / 103.36 ms / 113.49 ms**. The appendix has timings for all 43 queries.

| Result checks | 10 million rows | 50 million rows |
| --- | ---: | ---: |
| Original query executed through Prism | 43 / 43 | 43 / 43 |
| PG and Prism matched on the original SQL | 33 | 34 |
| PG and Prism matched after adding sort keys | 10 | 9 |
| Matching original result fingerprints across all three paths | 27 | 27 |

PG and Prism results were checked row by row for fully ordered output, and as row multisets for complete unordered output. The queries that needed extra ordering had either ties in a top-N result or an unordered `LIMIT`. The appendix reports PG and direct Parquet timings for those original queries. DuckDB's native AVG can return `DOUBLE`. Prism computes and returns AVG using PostgreSQL's rules. At 50 million rows, Q28's regex grouping and AVG ordering took 47.59 seconds on PG, 2.72 seconds on Prism, and 4.97 seconds over Parquet. The three-way totals use the original-result fingerprint criterion. [Expression routing and exact AVG](../query-routing.en.md)

## Loading and storage

The DuckDB CLI reads Parquet one shard at a time, decodes text, and converts date and timestamp fields. It pipes CSV directly into `psql COPY FROM STDIN`. The COPY time includes parsing and primary-key maintenance. The fixture preserves the 105 upstream columns, maps `HitColor` to `varchar(1)`, and adds a `bigint` primary key derived from the shard number and row ordinal. The direct path exposes the same columns and types through a `read_parquet` view. [Upstream schema](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/postgresql/create.sql)

After the Heap row count check, Prism registers the mirror. A worker scans a consistent Heap snapshot and writes batches through the DuckDB Appender. The timer ends when the mirror is ready and has reached the initial WAL watermark. At 50 million rows, the first `COUNT(*)` took about nine minutes outside these two intervals. PostgreSQL was observed waiting on WAL writes during that check.

| Item | 10 million rows | 50 million rows |
| --- | ---: | ---: |
| Compressed Parquet | 1.31 GiB | 6.74 GiB |
| PostgreSQL Heap and indexes | 6.76 GiB | 34.04 GiB |
| DuckDB mirror files | 1.79 GiB | 9.24 GiB |
| Mirror overhead relative to Heap and indexes | 26.5% | 27.1% |
| Peak temporary PG experiment directory | 11.07 GiB | 51.89 GiB |
| Peak temporary DuckDB-over-Parquet directory | 1.41 GiB | 6.74 GiB |
| PG COPY | 120.11 s | 770.75 s |
| Mirror registration to ready | 63.20 s | 300.96 s |

![Parquet, Heap and indexes, and mirror sizes alongside COPY and mirror readiness times at both data sizes](figures/clickbench/loading-storage.en.png)

Figure 2. Mirror size is the sum of the logical lengths of its database, WAL, and temporary files at readiness. The PG experiment peak uses sampled allocated blocks from the cluster, mirror, current input shard, WAL, and spills. The shared 50-million-row input took another 6.74 GiB. The experiment's shards, clusters, mirrors, and temporary build were removed. The Time Machine run created an APFS snapshot that can retain blocks from deleted files.

## Concurrency at 10 million rows

Each Prism client used a separate PG connection to the same Prism worker. For the direct path, DuckDB's C API provided separate connections to one shared instance. Each path used 10 DuckDB threads. Clients submitted requests for 30 seconds at each concurrency level, then waited for in-flight requests. Throughput divides completed requests by the measured duration, including that drain. P95 and P99 cover the mixed set of completed requests.

| Query | Work |
| --- | --- |
| Q04 | Count distinct user IDs |
| Q18 | Group by user, event minute and search phrase, then return the top 10 |
| Q20 | Count URLs that match a substring |
| Q28 | Extract referrer domains with a regex and sort by average referrer length |
| Q29 | Compute 90 `SUM` expressions |
| Q33 | Group visits by URL and return the top 10 |
| Q42 | Filter by site and date, aggregate by minute, and paginate |

Clients cycled through the seven queries from staggered starting points. Q18, Q28, and Q33 used deterministic ordering. Each result matched its path's serial reference. Prism completed 950 requests and DuckDB over Parquet completed 569, with zero errors and zero result differences. The Prism worker PID was the same before and after the run.

| Concurrent clients | Prism completions | Prism queries/s | Prism P95 / P99 (s) | Parquet completions | Parquet queries/s | Parquet P95 / P99 (s) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 207 | 6.86 | 0.63 / 0.66 | 123 | 3.98 | 1.19 / 1.27 |
| 4 | 240 | 7.90 | 1.43 / 1.76 | 143 | 4.62 | 2.56 / 3.11 |
| 8 | 257 | 8.12 | 3.30 / 4.19 | 146 | 4.43 | 5.59 / 8.39 |
| 16 | 246 | 7.27 | 7.69 / 11.37 | 157 | 4.41 | 13.15 / 24.71 |

![Throughput and P95 latency for shared Prism and DuckDB over Parquet at 1, 4, 8, and 16 clients](figures/clickbench/concurrency.en.png)

Figure 3. For this mix, Prism reached peak throughput at 8 clients and DuckDB over Parquet at 4. Both paths returned correct results at 16 clients, with P95 rising to 7.69 and 13.15 seconds. These observations cover 10 million rows, this query mix, and a 30-second submission window per level.

## Environment, reproduction, and raw records

The host was an Apple M1 Max with 10 CPU cores and 32 GiB of memory. The software was source-built PostgreSQL 19.0, pg_duckdb 1.2.2, DuckDB 2.0.1, and Prism 0.1.8. The two sizes used identical PG module binaries built from the `ff6049c` working tree with the routing changes applied. PG used C collation, UTC, 128 MiB of shared buffers, 4 MiB of `work_mem`, and up to two parallel workers per Gather. Each path reused a persistent connection, verified query results, warmed up twice, and took three timing samples. PG and Prism alternated timing runs within one disposable cluster. Direct Parquet timing ran separately. Runs used the natural cache state and client timings through receipt of results.

The [benchmark plan](../benchmark-plan.en.md#clickbench) documents commands and disk budgets. The runners are [PG / Prism](../../bench/clickbench.py), [DuckDB over Parquet](../../bench/clickbench_parquet.py), and [concurrency](../../bench/clickbench_concurrency.py). The raw files in the local `results/benchmark/` directory retain query text, individual samples, result fingerprints, build identifiers, and cleanup status.

| Run | JSON files |
| --- | --- |
| PG / Prism | `clickbench-10000000-threads10.json`, `clickbench-50000000-threads10.json` |
| DuckDB over Parquet | `clickbench-parquet-10000000-threads10.json`, `clickbench-parquet-50000000-threads10.json` |
| Concurrency at 10 million rows | `clickbench-prism-concurrency-10000000-threads10.json`, `clickbench-parquet-concurrency-10000000-threads10.json` |

## Appendix · Medians for all 43 original queries

Times are in ms. † marks queries included in the three-way totals at both sizes. A dash in a Prism column marks a query whose mirror result matched after adding sort keys.

<details>
<summary>Show per-query timings</summary>

| Query | 10M PG | 10M Prism | 10M Parquet | 50M PG | 50M Prism | 50M Parquet |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Q00 † | 404.35 | 4.41 | 4.05 | 7,280.01 | 3.99 | 10.07 |
| Q01 † | 710.93 | 7.31 | 4.94 | 7,300.19 | 16.60 | 14.06 |
| Q02 | 762.89 | 8.29 | 9.06 | 7,306.69 | 19.66 | 32.97 |
| Q03 | 595.90 | 9.27 | 10.17 | 7,226.14 | 24.25 | 35.60 |
| Q04 † | 2,779.92 | 25.89 | 25.77 | 20,816.85 | 103.36 | 113.49 |
| Q05 † | 3,585.33 | 26.14 | 64.94 | 24,643.68 | 92.48 | 257.70 |
| Q06 † | 580.94 | 6.69 | 7.24 | 6,909.63 | 17.78 | 25.66 |
| Q07 | 643.82 | 5.81 | 5.17 | 6,918.64 | 10.01 | 14.64 |
| Q08 † | 4,278.65 | 31.49 | 35.38 | 17,106.12 | 133.54 | 156.70 |
| Q09 | 4,921.82 | 49.37 | 54.70 | 18,293.86 | 214.30 | 235.00 |
| Q10 † | 837.65 | 13.99 | 20.33 | 7,607.40 | 51.20 | 83.00 |
| Q11 † | 868.80 | 16.26 | 23.36 | 7,676.84 | 59.90 | 92.10 |
| Q12 † | 1,292.16 | 30.74 | 79.78 | 10,677.38 | 119.23 | 298.56 |
| Q13 † | 1,120.89 | 49.33 | 100.37 | 9,556.90 | 197.38 | 406.19 |
| Q14 † | 1,430.14 | 35.22 | 81.61 | 11,077.86 | 119.24 | 318.18 |
| Q15 † | 2,845.87 | 31.76 | 30.01 | 27,375.28 | 127.18 | 146.73 |
| Q16 † | 3,396.79 | 53.34 | 89.92 | 22,349.31 | 260.78 | 424.31 |
| Q17 | 2,885.06 | — | 81.18 | 19,617.57 | — | 366.11 |
| Q18 | 4,026.91 | 116.72 | 146.71 | 28,373.58 | — | 694.51 |
| Q19 † | 564.86 | 7.86 | 5.12 | 6,426.44 | 20.15 | 14.95 |
| Q20 † | 899.41 | 111.91 | 147.21 | 7,114.90 | 462.10 | 525.91 |
| Q21 | 929.26 | — | 154.38 | 7,229.50 | — | 572.11 |
| Q22 | 971.85 | — | 280.18 | 6,706.66 | 316.58 | 1,284.12 |
| Q23 † | 874.96 | 69.42 | 212.09 | 6,926.20 | 130.44 | 632.60 |
| Q24 | 741.96 | — | 77.47 | 6,242.63 | — | 265.55 |
| Q25 † | 687.77 | 15.61 | 62.72 | 6,080.17 | 49.94 | 215.79 |
| Q26 † | 698.06 | 8.75 | 76.97 | 6,021.36 | 10.51 | 261.46 |
| Q27 | 1,116.75 | 66.98 | 193.84 | 7,361.35 | 277.82 | 737.38 |
| Q28 | 9,179.30 | 575.03 | 1,045.77 | 47,591.06 | 2,723.79 | 4,966.73 |
| Q29 † | 2,268.12 | 14.82 | 35.08 | 11,433.91 | 25.05 | 33.73 |
| Q30 | 2,849.64 | — | 71.95 | 19,314.90 | 137.84 | 259.41 |
| Q31 | 2,928.34 | — | 73.21 | 19,140.09 | — | 297.24 |
| Q32 | 10,563.48 | — | 130.05 | 83,849.85 | — | 568.77 |
| Q33 † | 6,293.92 | 97.07 | 191.09 | 50,531.03 | 595.50 | 816.07 |
| Q34 † | 6,238.40 | 127.52 | 191.78 | 52,604.31 | 660.95 | 812.72 |
| Q35 † | 1,690.35 | 34.60 | 32.41 | 14,781.21 | 152.99 | 131.59 |
| Q36 † | 956.18 | 14.75 | 61.45 | 7,899.36 | 16.22 | 61.90 |
| Q37 † | 841.38 | 9.48 | 75.59 | 7,428.70 | 9.23 | 77.54 |
| Q38 | 743.67 | — | 22.38 | 7,270.99 | — | 23.81 |
| Q39 | 917.74 | — | 105.31 | 7,722.33 | — | 106.31 |
| Q40 | 1,083.94 | — | 10.86 | 7,627.89 | — | 14.09 |
| Q41 † | 1,049.57 | 7.64 | 10.82 | 7,257.82 | 7.71 | 14.02 |
| Q42 † | 826.22 | 7.67 | 14.04 | 7,094.84 | 8.29 | 17.36 |

</details>
