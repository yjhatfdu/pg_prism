# Experimental automatic routing on ClickBench and TPC-H

2026-11-28 · [中文](auto-routing.zh.md)

Each query ran in native PostgreSQL, required mirror, and automatic routing modes on source-built PostgreSQL 19.0 and DuckDB 2.0.1 with ten DuckDB threads. ClickBench uses the first million-row shard. TPC-H SF 0.1 is used for calibration, followed by verification at SF 1.

The benchmark enables `prism.cost_based_routing` explicitly in the test session. The setting defaults to `off`, and the timings and routing decisions below reflect each experiment's conditions. [Session settings](../query-routing.en.md#choose-a-path-by-estimated-cost-experimental)

## Routing results

| Scale and model | Checked | Mirror choices | Material misroutes | With a mirror candidate | Total routing regret (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| ClickBench 1M · baseline | 43 | 41 | 2 | 0 | 368.84 |
| ClickBench 1M · calibrated | 43 | 43 | 0 | 0 | 0.00 |
| TPC-H SF 0.1 · baseline | 22 | 8 | 10 | 1 | 291.44 |
| TPC-H SF 0.1 · calibrated | 22 | 11 | 6 | 2 | 249.82 |
| TPC-H SF 1 · holdout | 22 | 14 | 8 | 0 | 2,357.12 |

A material misroute means the chosen path has a higher baseline median by at least 1 ms and 15% of the faster median. Routing regret sums those baseline differences, including differences below the threshold. Each mode uses a persistent connection with two warmups and five client timing samples. Mode order rotates. Concurrent compilation affected absolute latency during the ClickBench runs.

Timing uses the original SQL. For ClickBench ties or unordered limits, all three modes are also checked with the same deterministic ordering. An executed `EXPLAIN ANALYZE` confirms the automatic route. A low mirror cost conversion factor probes whether a mirror candidate exists for native decisions.

## Calibration changes

- ClickBench Q24 and Q26 sort by a timestamp outside the visible output. The automatic path retains PostgreSQL’s hidden column layout, lets DuckDB do the sort and limit, and returns the visible columns.
- The measured string predicates in ClickBench Q20 and Q21 and the regular expression in Q28 inform per-row expression costs. Small limits use the retained row count in the Top-N model, and scan cost still uses the referenced columns.
- TPC-H Q19 can turn cross-table OR and IN expressions into DuckDB MARK joins. The model adds startup work for list membership tests that remain in a cross-table OR.
- Relations that PostgreSQL flattens into the same query level can enter the cost comparison when the number of source occurrences matches, including some EXISTS queries. Queries that still require subplans use native plans.

After calibration, ClickBench Q24 and Q26 took 5.80 ms and 6.15 ms in automatic mode. The model estimated 84.18 ms for Q28, whose required mirror median was 88.15 ms in that run.

At TPC-H SF 0.1, Q19 chose PostgreSQL and took 3.57 ms automatically, versus 13.02 ms in required mirror mode. Material cost misroutes remained on Q09, Q16. Queries with material misroutes and no mirror candidate included Q13, Q15, Q17, Q18.

SF 1 used the same calibrated model. Material cost misroutes occurred on none. Queries with material misroutes and no mirror candidate included Q02, Q11, Q13, Q15, Q17, Q18, Q20, Q22.

## Per-query results

### ClickBench 1M · baseline

| Query | PG (ms) | Required mirror (ms) | Automatic (ms) | Auto path | Regret (ms) | Material misroute |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Q00 | 43.56 | 3.88 | 4.20 | Mirror | 0.00 | — |
| Q01 | 81.30 | 4.59 | 4.67 | Mirror | 0.00 | — |
| Q02 | 85.22 | 4.41 | 5.08 | Mirror | 0.00 | — |
| Q03 | 69.82 | 4.90 | 5.15 | Mirror | 0.00 | — |
| Q04 | 264.91 | 6.73 | 6.96 | Mirror | 0.00 | — |
| Q05 | 366.91 | 5.32 | 6.03 | Mirror | 0.00 | — |
| Q06 | 69.33 | 3.86 | 4.51 | Mirror | 0.00 | — |
| Q07 | 75.33 | 4.99 | 5.21 | Mirror | 0.00 | — |
| Q08 | 454.63 | 9.36 | 8.73 | Mirror | 0.00 | — |
| Q09 | 735.58 | 32.44 | 35.59 | Mirror | 0.00 | — |
| Q10 | 115.97 | 14.76 | 12.04 | Mirror | 0.00 | — |
| Q11 | 127.71 | 23.45 | 37.08 | Mirror | 0.00 | — |
| Q12 | 181.04 | 11.56 | 11.73 | Mirror | 0.00 | — |
| Q13 | 225.11 | 14.35 | 13.44 | Mirror | 0.00 | — |
| Q14 | 668.80 | 19.04 | 23.47 | Mirror | 0.00 | — |
| Q15 | 268.31 | 15.57 | 16.54 | Mirror | 0.00 | — |
| Q16 | 626.83 | 15.92 | 31.97 | Mirror | 0.00 | — |
| Q17 | 823.42 | 20.90 | 18.58 | Mirror | 0.00 | — |
| Q18 | 1,199.12 | 40.81 | 37.02 | Mirror | 0.00 | — |
| Q19 | 130.87 | 7.59 | 7.79 | Mirror | 0.00 | — |
| Q20 | 223.58 | 36.69 | 32.43 | Mirror | 0.00 | — |
| Q21 | 185.81 | 16.93 | 16.00 | Mirror | 0.00 | — |
| Q22 | 228.70 | 26.59 | 25.31 | Mirror | 0.00 | — |
| Q23 | 319.18 | 64.69 | 62.52 | Mirror | 0.00 | — |
| Q24 | 209.20 | 12.03 | 305.98 | PG | 197.17 | No candidate |
| Q25 | 251.63 | 16.47 | 12.31 | Mirror | 0.00 | — |
| Q26 | 181.96 | 10.29 | 143.19 | PG | 171.67 | No candidate |
| Q27 | 190.52 | 23.75 | 27.52 | Mirror | 0.00 | — |
| Q28 | 1,959.73 | 132.36 | 117.86 | Mirror | 0.00 | — |
| Q29 | 359.29 | 18.18 | 18.26 | Mirror | 0.00 | — |
| Q30 | 170.96 | 15.57 | 15.26 | Mirror | 0.00 | — |
| Q31 | 228.92 | 16.70 | 18.05 | Mirror | 0.00 | — |
| Q32 | 1,943.46 | 48.03 | 45.10 | Mirror | 0.00 | — |
| Q33 | 1,341.86 | 29.97 | 51.49 | Mirror | 0.00 | — |
| Q34 | 1,256.13 | 34.60 | 52.83 | Mirror | 0.00 | — |
| Q35 | 248.80 | 22.29 | 30.39 | Mirror | 0.00 | — |
| Q36 | 402.99 | 34.23 | 37.27 | Mirror | 0.00 | — |
| Q37 | 202.09 | 19.58 | 27.40 | Mirror | 0.00 | — |
| Q38 | 134.09 | 23.07 | 19.86 | Mirror | 0.00 | — |
| Q39 | 558.48 | 44.50 | 51.51 | Mirror | 0.00 | — |
| Q40 | 186.18 | 13.39 | 14.71 | Mirror | 0.00 | — |
| Q41 | 191.24 | 11.71 | 12.32 | Mirror | 0.00 | — |
| Q42 | 150.10 | 11.30 | 11.12 | Mirror | 0.00 | — |

### ClickBench 1M · calibrated

| Query | PG (ms) | Required mirror (ms) | Automatic (ms) | Auto path | Regret (ms) | Material misroute |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Q00 | 51.62 | 4.05 | 4.41 | Mirror | 0.00 | — |
| Q01 | 82.23 | 3.82 | 4.72 | Mirror | 0.00 | — |
| Q02 | 100.57 | 5.39 | 5.19 | Mirror | 0.00 | — |
| Q03 | 85.75 | 5.72 | 6.04 | Mirror | 0.00 | — |
| Q04 | 257.86 | 7.96 | 7.80 | Mirror | 0.00 | — |
| Q05 | 299.46 | 5.67 | 5.97 | Mirror | 0.00 | — |
| Q06 | 67.48 | 3.87 | 4.18 | Mirror | 0.00 | — |
| Q07 | 74.08 | 4.15 | 5.12 | Mirror | 0.00 | — |
| Q08 | 384.29 | 7.96 | 8.01 | Mirror | 0.00 | — |
| Q09 | 449.37 | 11.52 | 12.36 | Mirror | 0.00 | — |
| Q10 | 96.99 | 7.07 | 7.43 | Mirror | 0.00 | — |
| Q11 | 84.50 | 7.27 | 8.66 | Mirror | 0.00 | — |
| Q12 | 86.17 | 5.78 | 6.07 | Mirror | 0.00 | — |
| Q13 | 101.24 | 8.23 | 7.86 | Mirror | 0.00 | — |
| Q14 | 189.18 | 6.67 | 7.05 | Mirror | 0.00 | — |
| Q15 | 109.69 | 8.51 | 8.02 | Mirror | 0.00 | — |
| Q16 | 303.14 | 9.28 | 9.86 | Mirror | 0.00 | — |
| Q17 | 264.00 | 9.72 | 9.50 | Mirror | 0.00 | — |
| Q18 | 342.90 | 16.71 | 16.45 | Mirror | 0.00 | — |
| Q19 | 70.33 | 4.46 | 4.78 | Mirror | 0.00 | — |
| Q20 | 101.97 | 19.66 | 18.51 | Mirror | 0.00 | — |
| Q21 | 102.49 | 10.57 | 10.76 | Mirror | 0.00 | — |
| Q22 | 119.50 | 15.06 | 15.31 | Mirror | 0.00 | — |
| Q23 | 99.91 | 25.75 | 25.19 | Mirror | 0.00 | — |
| Q24 | 80.04 | 5.73 | 5.80 | Mirror | 0.00 | — |
| Q25 | 85.62 | 6.34 | 6.43 | Mirror | 0.00 | — |
| Q26 | 82.99 | 5.80 | 6.15 | Mirror | 0.00 | — |
| Q27 | 126.77 | 14.56 | 14.03 | Mirror | 0.00 | — |
| Q28 | 1,061.87 | 88.15 | 92.89 | Mirror | 0.00 | — |
| Q29 | 238.81 | 12.32 | 13.23 | Mirror | 0.00 | — |
| Q30 | 101.50 | 8.22 | 8.57 | Mirror | 0.00 | — |
| Q31 | 108.33 | 9.00 | 9.37 | Mirror | 0.00 | — |
| Q32 | 1,044.08 | 17.38 | 17.56 | Mirror | 0.00 | — |
| Q33 | 630.58 | 17.44 | 17.30 | Mirror | 0.00 | — |
| Q34 | 617.18 | 18.93 | 18.76 | Mirror | 0.00 | — |
| Q35 | 118.70 | 7.39 | 7.95 | Mirror | 0.00 | — |
| Q36 | 228.25 | 15.49 | 14.93 | Mirror | 0.00 | — |
| Q37 | 111.03 | 9.36 | 9.29 | Mirror | 0.00 | — |
| Q38 | 89.28 | 10.23 | 10.92 | Mirror | 0.00 | — |
| Q39 | 354.88 | 29.73 | 29.75 | Mirror | 0.00 | — |
| Q40 | 125.92 | 7.62 | 7.60 | Mirror | 0.00 | — |
| Q41 | 122.44 | 6.98 | 7.55 | Mirror | 0.00 | — |
| Q42 | 105.76 | 7.19 | 7.42 | Mirror | 0.00 | — |

### TPC-H SF 0.1 · baseline

| Query | PG (ms) | Required mirror (ms) | Automatic (ms) | Auto path | Regret (ms) | Material misroute |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Q01 | 107.87 | 9.63 | 9.54 | Mirror | 0.00 | — |
| Q02 | 11.52 | 11.10 | 11.53 | PG | 0.42 | — |
| Q03 | 27.01 | 9.41 | 9.69 | Mirror | 0.00 | — |
| Q04 | 10.57 | 9.37 | 10.59 | PG | 1.20 | — |
| Q05 | 16.24 | 11.78 | 11.24 | Mirror | 0.00 | — |
| Q06 | 16.19 | 5.64 | 5.87 | Mirror | 0.00 | — |
| Q07 | 34.81 | 11.28 | 33.83 | PG | 23.53 | No candidate |
| Q08 | 21.83 | 12.03 | 21.75 | PG | 9.80 | No candidate |
| Q09 | 71.36 | 17.85 | 74.18 | PG | 53.51 | No candidate |
| Q10 | 35.44 | 14.79 | 14.47 | Mirror | 0.00 | — |
| Q11 | 7.48 | 11.80 | 7.46 | PG | 0.00 | — |
| Q12 | 24.39 | 8.50 | 8.57 | Mirror | 0.00 | — |
| Q13 | 46.16 | 23.07 | 48.92 | PG | 23.09 | No candidate |
| Q14 | 7.40 | 6.29 | 6.60 | Mirror | 0.00 | — |
| Q15 | 9.75 | 6.50 | 9.43 | PG | 3.24 | No candidate |
| Q16 | 18.75 | 11.51 | 18.85 | PG | 7.23 | No candidate |
| Q17 | 37.59 | 8.89 | 37.94 | PG | 28.71 | No candidate |
| Q18 | 118.71 | 10.11 | 118.64 | PG | 108.60 | No candidate |
| Q19 | 3.52 | 9.83 | 9.91 | Mirror | 6.31 | Cost |
| Q20 | 6.16 | 9.57 | 4.81 | PG | 0.00 | — |
| Q21 | 38.54 | 12.75 | 39.40 | PG | 25.79 | No candidate |
| Q22 | 6.66 | 8.91 | 7.01 | PG | 0.00 | — |

### TPC-H SF 0.1 · calibrated

| Query | PG (ms) | Required mirror (ms) | Automatic (ms) | Auto path | Regret (ms) | Material misroute |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Q01 | 93.40 | 7.57 | 8.28 | Mirror | 0.00 | — |
| Q02 | 9.38 | 9.13 | 9.48 | PG | 0.24 | — |
| Q03 | 24.42 | 8.65 | 8.65 | Mirror | 0.00 | — |
| Q04 | 9.57 | 7.38 | 7.43 | Mirror | 0.00 | — |
| Q05 | 14.80 | 9.95 | 10.16 | Mirror | 0.00 | — |
| Q06 | 13.54 | 4.87 | 5.29 | Mirror | 0.00 | — |
| Q07 | 29.81 | 9.70 | 10.10 | Mirror | 0.00 | — |
| Q08 | 20.98 | 10.49 | 10.55 | Mirror | 0.00 | — |
| Q09 | 67.30 | 15.99 | 68.88 | PG | 51.31 | Cost |
| Q10 | 26.58 | 10.54 | 10.88 | Mirror | 0.00 | — |
| Q11 | 5.26 | 8.78 | 5.37 | PG | 0.00 | — |
| Q12 | 21.79 | 7.11 | 7.59 | Mirror | 0.00 | — |
| Q13 | 43.35 | 21.20 | 44.17 | PG | 22.14 | No candidate |
| Q14 | 7.18 | 6.21 | 6.43 | Mirror | 0.00 | — |
| Q15 | 9.39 | 7.13 | 9.40 | PG | 2.25 | No candidate |
| Q16 | 18.74 | 12.46 | 19.24 | PG | 6.28 | Cost |
| Q17 | 37.31 | 8.89 | 37.52 | PG | 28.42 | No candidate |
| Q18 | 157.24 | 18.08 | 160.95 | PG | 139.16 | No candidate |
| Q19 | 4.14 | 13.02 | 3.57 | PG | 0.00 | — |
| Q20 | 7.65 | 11.25 | 7.65 | PG | 0.00 | — |
| Q21 | 53.89 | 14.68 | 17.62 | Mirror | 0.00 | — |
| Q22 | 8.56 | 11.99 | 8.82 | PG | 0.00 | — |

### TPC-H SF 1 · holdout

| Query | PG (ms) | Required mirror (ms) | Automatic (ms) | Auto path | Regret (ms) | Material misroute |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Q01 | 886.86 | 18.21 | 18.19 | Mirror | 0.00 | — |
| Q02 | 183.74 | 11.89 | 186.40 | PG | 171.86 | No candidate |
| Q03 | 275.41 | 16.36 | 16.75 | Mirror | 0.00 | — |
| Q04 | 161.98 | 14.44 | 14.26 | Mirror | 0.00 | — |
| Q05 | 490.60 | 18.89 | 18.69 | Mirror | 0.00 | — |
| Q06 | 196.06 | 8.57 | 8.73 | Mirror | 0.00 | — |
| Q07 | 2,280.27 | 17.17 | 18.23 | Mirror | 0.00 | — |
| Q08 | 203.72 | 18.30 | 18.41 | Mirror | 0.00 | — |
| Q09 | 728.94 | 44.44 | 43.45 | Mirror | 0.00 | — |
| Q10 | 260.12 | 34.18 | 34.50 | Mirror | 0.00 | — |
| Q11 | 39.86 | 9.04 | 39.66 | PG | 30.82 | No candidate |
| Q12 | 242.24 | 14.81 | 14.58 | Mirror | 0.00 | — |
| Q13 | 347.29 | 47.67 | 355.70 | PG | 299.62 | No candidate |
| Q14 | 109.32 | 14.04 | 13.99 | Mirror | 0.00 | — |
| Q15 | 160.15 | 10.85 | 158.64 | PG | 149.30 | No candidate |
| Q16 | 112.11 | 32.42 | 32.11 | Mirror | 0.00 | — |
| Q17 | 394.92 | 13.62 | 393.56 | PG | 381.31 | No candidate |
| Q18 | 1,134.27 | 28.01 | 1,148.74 | PG | 1,106.26 | No candidate |
| Q19 | 36.93 | 16.02 | 16.66 | Mirror | 0.00 | — |
| Q20 | 214.23 | 18.70 | 217.97 | PG | 195.53 | No candidate |
| Q21 | 1,253.36 | 27.65 | 27.86 | Mirror | 0.00 | — |
| Q22 | 38.13 | 15.71 | 38.01 | PG | 22.42 | No candidate |

## Cost comparisons for complex queries

PostgreSQL turned Q18’s IN subquery into a join, with its GROUP BY and HAVING still in a derived relation. The diagnostic run found one RTE_SUBQUERY among the four inputs, where the previous estimator stopped. Q13 also had a derived aggregate. Q15 had a CTE and InitPlan, Q02, Q17, and Q20 had SubPlans, and Q11 and Q22 had InitPlans.

These queries can now enter cost comparison after PostgreSQL builds the complete native plan. The estimate charges each table occurrence for the referenced columns and uses intermediate PostgreSQL row estimates to approximate join and aggregate work. A winning mirror uses the required mirror mode’s SQL conversion and execution with the full native fallback. EXPLAIN reports `Cost estimate: Whole query`.

The eight queries generated candidates at SF 0.1 and SF 1. Results matched across the three modes for all 22 queries at each scale. The new model had 3 material misroutes at SF 0.1. At SF 1, automatic routing chose 21 mirrors and had 1 material misroutes.

| Query | SF 1 native PG (ms) | SF 1 required mirror (ms) | SF 1 automatic (ms) | Automatic path |
| --- | ---: | ---: | ---: | --- |
| Q02 | 265.49 | 22.91 | 19.72 | Mirror |
| Q11 | 56.58 | 19.37 | 60.55 | PG |
| Q13 | 686.16 | 70.71 | 71.06 | Mirror |
| Q15 | 243.94 | 21.52 | 21.72 | Mirror |
| Q17 | 737.96 | 28.51 | 28.45 | Mirror |
| Q18 | 1,580.57 | 56.15 | 49.08 | Mirror |
| Q20 | 258.04 | 38.73 | 34.45 | Mirror |
| Q22 | 54.95 | 30.55 | 29.38 | Mirror |

Q11 was the remaining material misroute at SF 1. Its whole-query mirror estimate of 13.38 ms exceeded the native plan's 10,367.11 cost units after conversion and margin. The required mirror median was 19.37 ms, and native PostgreSQL took 56.58 ms in the same run.

Full samples and plans are available locally in `results/benchmark/auto-tpch-sf0.1-whole-query.json` and `results/benchmark/auto-tpch-sf1-whole-query.json`.

## InitPlan cost calibration for Q11

At SF 1, native Q11 computes the `HAVING` threshold in a scalar `InitPlan` that runs once and takes about 16.33 ms. The main query and the `InitPlan` each perform 396 index scans on `partsupp` under a nested loop, fetching 80 rows per scan. PostgreSQL estimates 32,000 rows for each join and each produces 31,680. Across three warm-cache `EXPLAIN (ANALYZE, BUFFERS)` runs, the two index scans took a combined median of 24.55 ms. The query recorded 66,118 shared block hits and zero shared block reads. Disabling nested loops in the diagnostic session switched PostgreSQL to hash joins and sequential scans, raising median execution time from 46.25 ms to 82.14 ms. [PostgreSQL 19 EXPLAIN](https://www.postgresql.org/docs/19/using-explain.html)

PostgreSQL already charges for the `InitPlan`. At Prism's existing conversion rate, the native total of 10,367.11 cost units corresponds to roughly 10.37 ms, below the measured time of the two index scans and their heap fetches. Prism now uses `prism.cost_pg_index_heap_tuple_us` for scalar `InitPlan` nodes with this access pattern. Its default is 0.35 microseconds per tuple. The SF 1 estimate of 64,000 heap tuples gives a comparison floor of 22,400 cost units. The mirror wins at 15,386.45 cost units including its margin. PostgreSQL's native plan still reports 10,367.11.

For each scale, four sessions rotated execution order and collected five client timings each after warm-up. The disabled run set the session parameter to `0`. The enabled run used the default.

| Q11 scale | Native PG (ms) | Required mirror (ms) | Automatic with calibration disabled (ms) | Automatic with calibration enabled (ms) |
| --- | ---: | ---: | ---: | ---: |
| SF 0.1 | 5.36 | 9.68 | PG · 5.43 | PG · 5.10 |
| SF 1 | 43.04 | 9.86 | PG · 43.69 | Mirror · 10.06 |

All 22 queries at both scales passed result comparison across native PostgreSQL, required mirror, and automatic routing. At SF 1, the mirror was both selected and faster for all 22 queries in this run. SF 0.1 still had three material misroutes (Q09, Q13, and Q16). Full timings, native profiles, and plans are available locally in `results/benchmark/auto-tpch-sf1-initplan.json` and `results/benchmark/auto-tpch-sf0.1-initplan.json`.

## Reproduction

Add `--auto-route` to the [ClickBench and TPC-H commands](../benchmark-plan.en.md). Use `--shards 1` for ClickBench and `--scale-factor 0.1` or `--scale-factor 1` for TPC-H. The temporary clusters and their data were removed after each tier.

The local `results/benchmark/` directory contains `auto-clickbench-1m-baseline.json`, `auto-clickbench-1m-calibrated.json`, `auto-tpch-sf0.1-baseline.json`, `auto-tpch-sf0.1-calibrated.json`, `auto-tpch-sf1-holdout.json` with the original SQL, individual timings, plans, result fingerprints, and build identifiers.
