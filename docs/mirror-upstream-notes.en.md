# pg_prism upstream integration experiments

[中文](mirror-upstream-notes.md)

November 26, 2026 · PostgreSQL 19.0 · macOS arm64

These experiments tested upstream PostgreSQL, DuckDB, Quack, and pg_duckdb integration during development. [Installation guide](install.md) · [Query routing](query-routing.en.md)

PostgreSQL Heap remains the source of truth. For each database with mirrors, one PostgreSQL background worker per node owns a persistent DuckDB instance. The worker starts Quack inside that instance and holds the local write connection. PostgreSQL backends connect as Quack clients for mirror queries and send complete analytical SQL to the shared instance. Ordinary sessions use PostgreSQL. Analytical sessions explicitly enable `prism.enabled` to try mirror routing.

The same worker handles writes. It first bulk loads a consistent snapshot from the local Heap, then logically decodes local WAL and commits batches asynchronously using the local DuckDB write connection. Physical replication carries PostgreSQL data. Once a new hot standby reaches consistency, it uses the same initialization path. Full rebuilds provide initial state and recovery from invalidation, with online queries and continuous changes using the same DuckDB instance.

```mermaid
flowchart LR
    PG["PostgreSQL Heap and WAL"]
    B["PostgreSQL backend<br/>Permissions, routing and SQL conversion"]
    subgraph W["PostgreSQL background worker"]
        A["Heap snapshot import<br/>WAL decoding and batch writes"]
        Q["Quack listener"]
        D[("Shared DuckDB instance")]
        A -->|Local connection| D
        Q -->|Execute the full query in the worker| D
    end
    PG --> A
    B -->|Quack| Q
    Q -->|Result batches| B
    B -->|Native execution or fallback| PG
```

## Versions and environment

| Component | Pinned version | Use in the experiment |
| --- | --- | --- |
| PostgreSQL | `19.0`, `REL_19_0` at `5c839a2a08b9b87a349be97371fac6c5a2873b10` | Built from the official tarball after verifying SHA-256. Used the same binaries for PGXS, the primary, the standby, and the standalone pg_duckdb instance. |
| pg_duckdb | `v1.2.2`, `4e921ffbe4a16b3caec6cf24ca0151fa9d88032d` | Built upstream extension sources with PostgreSQL 19.0's `pg_config`. This release provided PG 19 builds. |
| DuckDB | `v2.0.1`, `8d78114e90a53823803660bf821f6073ac87da8c` | Matches the pg_duckdb submodule commit. The extensions used the official macOS arm64 library. The file concurrency experiment used the matching official CLI. |

The source archive was `postgresql-19.0.tar.bz2` with SHA-256 `a89fd70efbad6a08c7dbed8d4872e3af30170d9e5ca9dc7906523be95b4e692d`. The configuration was `--prefix=<temporary directory>/pg19 --without-readline --with-lz4 --with-zstd`. The build used Bison 3.8.2 and located Homebrew’s ICU, LZ4, and Zstd through `PKG_CONFIG_PATH`. PGXS built the extensions. Command-line Make overrides linked macOS `libc++`, LZ4, and the official `libduckdb.dylib` with the original upstream sources. Tests initialized the database with `initdb --no-locale -E UTF8`. [PostgreSQL 19.0 source release](https://www.postgresql.org/ftp/source/v19.0/) · [pg_duckdb v1.2.2](https://github.com/duckdb/pg_duckdb/releases/tag/v1.2.2) · [DuckDB v2.0.1](https://github.com/duckdb/duckdb/releases/tag/v2.0.1)

## Checks and observations

| Experiment | Observation |
| --- | --- |
| Export a snapshot on PostgreSQL 19.0 primary and hot standby | `CREATE_REPLICATION_SLOT ... LOGICAL pgoutput (SNAPSHOT 'export')` returned a `consistent_point` and snapshot name on both. After export, the writer updated a row, deleted another, and inserted a third. The read-only `REPEATABLE READ` transaction importing the snapshot still saw the original two rows. |
| Snapshot and CDC handoff | On both nodes, `pg_logical_slot_peek_binary_changes` returned `Begin → Relation → Update → Delete → Insert → Commit`. A second peek returned the same events, with the rolled-back insert absent. Consumption advanced `confirmed_flush_lsn` and the subsequent peek was empty. The standby used `pg_basebackup`, physical replication, and `hot_standby_feedback`. |
| In-process decoding initialization on PostgreSQL 19.0 | A temporary PGXS C module started a dynamic worker on each node. The worker called internal slot and snapshot APIs to create a temporary `pgoutput` slot and scanned Heap through SPI using the paired snapshot. Both nodes returned two rows. The system and module used the unmodified PostgreSQL 19.0 source. |
| Unmodified pg_duckdb | `CREATE EXTENSION pg_duckdb` succeeded. Default `EXPLAIN` showed `Aggregate → Seq Scan`. With `duckdb.force_execution`, it showed `Custom Scan (DuckDBScan)` and scanned the PostgreSQL source table. Both paths returned `2` for `COUNT` and `5` for `SUM`. |
| Cached plans | With `force_generic_plan`, the prepared statement continued using `DuckDBScan` after `duckdb.force_execution` was turned off. `DISCARD PLANS` switched it back to `Seq Scan`. |
| Cross-process access to a DuckDB file | A second process opening the same file read-only hit the file lock while the writer held it open. Quack executes the PostgreSQL reads inside the process that owns the shared DuckDB instance. |
| Standalone Quack 2.0.1 | The DuckDB process held a write connection and ran a loopback Quack listener. A separate client saw one row before a server commit and two afterward, and ran parameterized `PREPARE` and `EXECUTE` through `CONNECT`. |
| PostgreSQL 19.0 shared instance | A temporary PGXS C worker held one DuckDB file and ran Quack. Two PostgreSQL backends used unmodified pg_duckdb's `duckdb.query` to call `quack_query` and aggregate remotely. The worker read a local logical slot using `pgoutput`, committed four inserts from one PostgreSQL transaction via the Appender, then acknowledged the slot. Both sessions saw zero rows before the source commit and four rows with checksum 10 after application. The rolled-back insert was absent. The DuckDB watermark and PostgreSQL slot progress passed checks. |
| SQL semantics | PostgreSQL 19.0 returns `0` for native `1/2`, while DuckDB 2.0.1 returns `0.5`. Upstream pg_duckdb converts types and expressions. For example, `SUM(integer)` returned PostgreSQL `int8`. |

An idle hot standby may need to wait for a running-transactions WAL record from the primary. The test used `pg_log_standby_snapshot()` on the primary to generate one. PostgreSQL 19 enables logical decoding dynamically with slots under `wal_level=replica`. This experiment used a fixed `wal_level=logical`, with dynamic activation tested separately. [PostgreSQL 19 logical decoding](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html) · [Replication protocol](https://www.postgresql.org/docs/19/protocol-replication.html) · [DuckDB 2.0 concurrency](https://duckdb.org/docs/2.0/connect/concurrency)

## Source entry points

| Area | Upstream APIs |
| --- | --- |
| PostgreSQL snapshot and slot | `CreateInitDecodingContext` → `DecodingContextFindStartpoint` → `SnapBuildInitialSnapshot` → `RestoreTransactionSnapshot`, following the walsender `SNAPSHOT 'use'` branch |
| PostgreSQL CDC | `CreateDecodingContext`, `XLogReadRecord`, `LogicalDecodingProcessRecord`, `LogicalConfirmReceivedLocation`, following `pg_logical_slot_get_changes_guts` |
| Routing | `DuckdbPlannerHook_Cpp`, `NeedsDuckdbExecution`, `ShouldTryToUseDuckdbExecution` |
| SQL conversion | `DuckdbPrepare`, `pgduckdb_get_querydef` |
| Results and execution | `Duckdb_BeginCustomScan_Cpp`, `Duckdb_ExecCustomScan_Cpp`, upstream and downstream type mappings |
| Initial load | `PostgresTableReader::InitUnsafe` builds a `QueryDesc` with `GetActiveSnapshot()`. `PostgresScan` converts tuples into columnar data. |

[PostgreSQL walsender](https://github.com/postgres/postgres/blob/5c839a2a08b9b87a349be97371fac6c5a2873b10/src/backend/replication/walsender.c#L1255) · [PostgreSQL SQL decoding path](https://github.com/postgres/postgres/blob/5c839a2a08b9b87a349be97371fac6c5a2873b10/src/backend/replication/logical/logicalfuncs.c#L99) · [Planner hook](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_hooks.cpp#L264) · [DuckDB prepare](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_planner.cpp#L180) · [CustomScan](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_node.cpp#L119) · [Heap scanner](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/scan/postgres_table_reader.cpp#L54)
