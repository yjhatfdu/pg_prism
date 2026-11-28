# Mirror initialization with DuckDB Postgres Scanner

[中文](initialization-postgres-experiment.md) · [Mirror operations](operations.en.md#cdc-batching-and-source-table-ddl)

The experiment ran on November 26, 2026 on an Apple M1 Max using source-built PostgreSQL 19.0, DuckDB 2.0.1, and the official `postgres_scanner` extension at `8b9d0bbe8d`. Both paths used the same experimental pg_prism build, PostgreSQL logical slot, DuckDB mirror schema, primary key index, two DuckDB threads, and existing CDC path. The scanner connected to local PostgreSQL over a Unix socket and used binary `COPY`. Each scan task covered 128 Heap pages.

## Snapshot and CDC handoff

1. The worker used the existing logical slot initialization to obtain a paired snapshot and consistent LSN. The scanner path used `ExportSnapshot(GetActiveSnapshot())` and kept the exporting transaction open.
2. On the same DuckDB connection, it attached local PostgreSQL read-only and set `REPEATABLE READ`. After opening the DuckDB transaction, it ran `SET TRANSACTION SNAPSHOT` on PostgreSQL using `postgres_execute(..., modifies_database=false)`, then executed `INSERT INTO mirror SELECT …` through the same attachment. The server log showed that both connections running binary `COPY` imported the snapshot before their first copy. The scanner re-exported the first connection's snapshot for the second connection, preserving visibility.
3. After DuckDB committed the mirror, the existing CDC path continued from the paired logical slot start position. The test waited until both `applied_lsn` and the slot's `confirmed_flush_lsn` covered the end of the writes.

PostgreSQL logical decoding streams changes after the paired snapshot. In a parallel `REPEATABLE READ` scan, the scanner re-exports its current remote snapshot for additional reader connections to import. [PostgreSQL 19 exported snapshots](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html#LOGICALDECODING-EXPLANATION-EXPORTED-SNAPSHOTS) · [DuckDB parallel scans and snapshots](https://duckdb.org/2022/09/30/postgres-scanner#transactional-synchronization)

To reproduce, use a source-built PostgreSQL installation with pg_duckdb and pg_prism installed. The DuckDB extension directory needs Quack, HTTPFS, and Postgres Scanner builds matching the CLI. The script copies the PostgreSQL installation and builds the experimental worker in a temporary directory.

```sh
"$DUCKDB_CLI" -c "SET extension_directory='$DUCKDB_EXTENSIONS'; INSTALL postgres;"
python3 test/initialization.py --pg-prefix "$PG19_PREFIX" \
  --duckdb "$DUCKDB_CLI" --duckdb-include "$DUCKDB_INCLUDE" \
  --extension-dir "$DUCKDB_EXTENSIONS" --rows 1000000 --trials 3
```

## Correctness checks

After the worker obtained its snapshot and before scanning began, the writer committed an insert, update, and delete in one transaction. Once the scan started, it ran 20 transactions with updates, deletes, and inserts. Each transaction also rolled back an insert using a savepoint. A separate transaction began before the scan and committed a primary key change after it ended. Both checks hashed a full-column CSV ordered by primary key with SHA-256. The first compared the initial DuckDB mirror before CDC to the PostgreSQL data before the writes, and the second compared the caught-up mirror to the final PostgreSQL data.

Heap and Scanner on the primary and Scanner on a physical hot standby passed both checks. Each run had 20 commits during scanning and kept the original worker and logical slot. The control omitted `SET TRANSACTION SNAPSHOT`. Its initial mirror check failed and the final check passed after replay. Idempotent merging concealed the initial divergence in this case, so the test checks the initial mirror before CDC independently.

## Initialization throughput

Each primary started with one million rows. There were three runs per group with alternating order. The narrow table had two `BIGINT` columns, with 42.2 MiB in its Heap. The mixed table added an `INTEGER` column and nullable `TEXT` with 96-byte non-null values, totaling 136.1 MiB. Heap sizes exclude indexes. Seeding and validation reads kept the workload close to warm-cache conditions. In the concurrent groups, one connection committed 20 write transactions during the scan and a separate transaction spanned the scan.

Timing began after the paired snapshot was ready and the test released its gate. It ended after the DuckDB commit and cleanup. Scanner time included extension load, connection setup, snapshot import, and detach after commit. Slot creation, checksums, and CDC catch-up were outside the interval. All 24 runs passed full-data checks both before and after CDC.

| Data and write load | Heap + Appender median | DuckDB Scanner median | Heap million rows/s | Scanner million rows/s |
| --- | ---: | ---: | ---: | ---: |
| Narrow, no concurrent writes | 252 ms | 435 ms | 3.97 | 2.30 |
| Narrow, concurrent writes | 253 ms | 440 ms | 3.96 | 2.27 |
| Mixed, no concurrent writes | 839 ms | 782 ms | 1.19 | 1.28 |
| Mixed, concurrent writes | 804 ms | 820 ms | 1.24 | 1.22 |

Scanner reached about 57–58% of Heap throughput on the narrow table. The mixed-table ranges overlapped, with 781–821 ms for Heap and 807–937 ms for Scanner under concurrent writes. These measurements support retaining the local Heap scan as the default. The Scanner path remains available for reproduction. Cold cache, more scanner threads, concurrent DDL, and large TOAST values are untested in this experiment.
