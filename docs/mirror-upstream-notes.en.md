# pg_prism early research notes

[中文](mirror-upstream-notes.md)

November 26, 2026 · PostgreSQL 19.0 · macOS arm64

These notes record the initial integration experiments and the implementation scope proposed at the time. See the [README](../README.md), [installation guide](install.md), and [routing guide](query-routing.en.md) for the current version.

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

The source archive was `postgresql-19.0.tar.bz2` with SHA-256 `a89fd70efbad6a08c7dbed8d4872e3af30170d9e5ca9dc7906523be95b4e692d`. The configuration was `--prefix=<temporary directory>/pg19 --without-readline --with-lz4 --with-zstd`. The host used `PKG_CONFIG_PATH` to locate Homebrew ICU, LZ4, and Zstd, and used Bison 3.8.2. PGXS built the extensions. Command-line Make overrides linked macOS `libc++`, LZ4, and the official `libduckdb.dylib` with the original upstream sources. Tests initialized the database with `initdb --no-locale -E UTF8`. [PostgreSQL 19.0 source release](https://www.postgresql.org/ftp/source/v19.0/) · [pg_duckdb v1.2.2](https://github.com/duckdb/pg_duckdb/releases/tag/v1.2.2) · [DuckDB v2.0.1](https://github.com/duckdb/duckdb/releases/tag/v2.0.1)

The Markdown attachment linked in the original conversation was unavailable in the local workspace and accessible attachment list. The text of the “介绍改进” conversation defined the initial scope.

## Checks and observations

| Experiment | Observation |
| --- | --- |
| Export a snapshot on PostgreSQL 19.0 primary and hot standby | `CREATE_REPLICATION_SLOT ... LOGICAL pgoutput (SNAPSHOT 'export')` returned a `consistent_point` and snapshot name on both. After export, the writer updated a row, deleted another, and inserted a third. The read-only `REPEATABLE READ` transaction importing the snapshot still saw the original two rows. |
| Snapshot and CDC handoff | On both nodes, `pg_logical_slot_peek_binary_changes` returned `Begin → Relation → Update → Delete → Insert → Commit`. A second peek returned the same events, with the rolled-back insert absent. Consumption advanced `confirmed_flush_lsn` and the subsequent peek was empty. The standby used `pg_basebackup`, physical replication, and `hot_standby_feedback`. |
| In-process decoding initialization on PostgreSQL 19.0 | A temporary PGXS C module started a dynamic worker on each node. The worker called internal slot and snapshot APIs to create a temporary `pgoutput` slot and scanned Heap through SPI using the paired snapshot. Both nodes returned two rows. The system and module used the unmodified PostgreSQL 19.0 source. |
| Unmodified pg_duckdb | `CREATE EXTENSION pg_duckdb` succeeded. Default `EXPLAIN` showed `Aggregate → Seq Scan`. With `duckdb.force_execution`, it showed `Custom Scan (DuckDBScan)` and scanned the PostgreSQL source table. Both paths returned `2` for `COUNT` and `5` for `SUM`. |
| Cached plans | With `force_generic_plan`, the prepared statement continued using `DuckDBScan` after `duckdb.force_execution` was turned off. `DISCARD PLANS` switched it back to `Seq Scan`. `prism.enabled` therefore requires plan invalidation and execution-time checks. |
| Cross-process access to a DuckDB file | A second process opening the same file read-only hit the file lock while the writer held it open. Quack executes the PostgreSQL reads inside the process that owns the shared DuckDB instance. |
| Standalone Quack 2.0.1 | The DuckDB process held a write connection and ran a loopback Quack listener. A separate client saw one row before a server commit and two afterward, and ran parameterized `PREPARE` and `EXECUTE` through `CONNECT`. |
| PostgreSQL 19.0 shared instance | A temporary PGXS C worker held one DuckDB file and ran Quack. Two PostgreSQL backends used unmodified pg_duckdb's `duckdb.query` to call `quack_query` and aggregate remotely. The worker read a local logical slot using `pgoutput`, committed four inserts from one PostgreSQL transaction via the Appender, then acknowledged the slot. Both sessions saw zero rows before the source commit and four rows with checksum 10 after application. The rolled-back insert was absent. The DuckDB watermark and PostgreSQL slot progress passed checks. |
| SQL semantics | PostgreSQL 19.0 returns `0` for native `1/2`, while DuckDB 2.0.1 returns `0.5`. Upstream pg_duckdb converts types and expressions. For example, `SUM(integer)` returned PostgreSQL `int8`. Prism needs differential tests for the expressions it routes. |

An idle hot standby may need to wait for a running-transactions WAL record from the primary. The test used `pg_log_standby_snapshot()` on the primary to generate one. PostgreSQL 19 enables logical decoding dynamically with slots under `wal_level=replica`. This experiment used a fixed `wal_level=logical`, with dynamic activation tested separately. [PostgreSQL 19 logical decoding](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html) · [Replication protocol](https://www.postgresql.org/docs/19/protocol-replication.html) · [DuckDB 2.0 concurrency](https://duckdb.org/docs/2.0/connect/concurrency)

## Source entry points

| Module | Reusable APIs | Behavior to validate in Prism |
| --- | --- | --- |
| PostgreSQL snapshot and slot | `CreateInitDecodingContext` → `DecodingContextFindStartpoint` → `SnapBuildInitialSnapshot` → `RestoreTransactionSnapshot`, following the walsender `SNAPSHOT 'use'` branch | Initialize before a normal transaction snapshot is taken. Scan with the paired snapshot and retain the consistent starting position of that slot. |
| PostgreSQL CDC | `CreateDecodingContext`, `XLogReadRecord`, `LogicalDecodingProcessRecord`, `LogicalConfirmReceivedLocation`, following `pg_logical_slot_get_changes_guts` | Read up to the primary flush or standby replay boundary. Handle whole transactions, idle WAL, `ERROR` cleanup, and worker restart. The prototype used SQL peek and advanced after commit. Production consumption uses a worker loop holding the decoding context. |
| Routing | `DuckdbPlannerHook_Cpp`, `NeedsDuckdbExecution`, `ShouldTryToUseDuckdbExecution` | Preserve upstream DuckDB query behavior. Route queries explicitly enabled for Prism when all sources qualify and retain native execution for ordinary queries. |
| SQL conversion | `DuckdbPrepare`, `pgduckdb_get_querydef` | Retain original Query permissions and map relation OIDs to internal DuckDB table names. The backend sends complete SQL through a dedicated Quack client connection. |
| Results and execution | `Duckdb_BeginCustomScan_Cpp`, `Duckdb_ExecCustomScan_Cpp`, upstream and downstream type mappings | Integrate Quack preparation, binding, result batches, and cancellation. Use the native output descriptor as the contract and recheck generation, privileges, and freshness at execution. Upstream re-prepare failures are errors, so Prism requires its own fallback path. |
| Initial load | `PostgresTableReader::InitUnsafe` builds a `QueryDesc` with `GetActiveSnapshot()`. `PostgresScan` converts tuples into columnar data. | Start with a scan and batched load on the same worker thread. Scanner reuse needs coverage for C++ exceptions, PostgreSQL `ERROR`, cancellation, parallel scans, and cleanup. |

[PostgreSQL walsender](https://github.com/postgres/postgres/blob/5c839a2a08b9b87a349be97371fac6c5a2873b10/src/backend/replication/walsender.c#L1255) · [PostgreSQL SQL decoding path](https://github.com/postgres/postgres/blob/5c839a2a08b9b87a349be97371fac6c5a2873b10/src/backend/replication/logical/logicalfuncs.c#L99) · [Planner hook](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_hooks.cpp#L264) · [DuckDB prepare](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_planner.cpp#L180) · [CustomScan](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_node.cpp#L119) · [Heap scanner](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/scan/postgres_table_reader.cpp#L54)

## Original first-version scope

### Worker, initial copy and CDC

- Start with one ordinary persistent Heap table with a primary key per database. Store its definition in PostgreSQL through `prism.create_mirror(regclass)` and keep the DuckDB file in a node-local directory outside PGDATA. Hot standby starts from the replicated definition and tracks readiness locally. PostgreSQL Heap serves queries during startup, rebuild, and catch-up.
- Scan Heap with the snapshot exported from the durable logical slot, then batch load columns into the worker's DuckDB instance. Decode WAL accumulated during the copy and enter `READY` after catch-up. Persist the system identifier, database OID, timeline, mirror generation, source schema fingerprint, and contiguous applied watermark.
- Group whole PostgreSQL transactions into size- and time-bounded batches. Use the Appender or `DataChunk` for inserts, then validate key-based set operations on a staging batch for updates and deletes. Preserve per-key order and source transaction boundaries. Commit the mirror and applied end LSN atomically in DuckDB before acknowledging the slot. Deduplicate from the persisted position on restart and rebuild for an ahead or invalid slot or diverged history. [DuckDB Appender](https://duckdb.org/docs/2.0/clients/c/appender)
- Track snapshot freshness, the last mirrored commit, and contiguous WAL consumption. During idle periods, advance the coverage watermark only after proving that all preceding WAL has been processed. Use replay position on standby. Test how long snapshots affect WAL retention, catalog cleanup, and primary VACUUM.
- Cover primary key updates, unchanged TOAST columns, rollbacks, cross-table transactions, and redelivery. Handle `TRUNCATE` or invalidate its mirror. Establish reliable invalidation for DDL, privilege changes, rewrites, and slot loss. Relation descriptions in the logical replication stream arrive with subsequent DML, which can delay detection of DDL. [PostgreSQL 19 logical replication restrictions](https://www.postgresql.org/docs/19/logical-replication-restrictions.html)

### Quack query routing

- Start with standalone top-level, single-table, read-only `SELECT` and a small SQL and data type allowlist. Resolve relations and check the original table and column permissions in the backend. Execute RLS, locking reads, system columns, and mixed-table queries in PostgreSQL.
- Send complete SQL on a dedicated Quack connection so scans, aggregates, and later joins run in the shared instance. Convert result batches to PostgreSQL rows in the backend. Keep Quack threads on DuckDB work and leave PostgreSQL catalog access, Heap reads, and decoding to the worker thread.
- Bind Quack to loopback with internal credentials and server-side read-only authorization for accepted mirror SQL. Default Quack token authentication permits arbitrary SQL after authentication. Validate separate read authorization and isolation of internal connections for production. [Quack 2.0 overview](https://duckdb.org/docs/2.0/quack/overview) · [Quack security](https://duckdb.org/docs/2.0/quack/security) · [PostgreSQL 19 background workers](https://www.postgresql.org/docs/19/bgworker.html)
- Fall back to the native plan with its PostgreSQL snapshot and output descriptor when the worker is unavailable, mirror state changes, lag exceeds the limit, or SQL is unsupported. Validate mode switches, role, generation, and availability at execution and choose a path before yielding the first row. Test invalidation for prepared statements and `SET LOCAL` rollback.

## Original acceptance criteria

- **P0** On source-built PostgreSQL 19.0, verify embedded DuckDB and Quack in a worker, concurrent access by PostgreSQL backends, visibility after commit, and slot advancement. The initial test used one integer key and insertion batches, with explicit Quack calls in SQL. Remote prepare, cancellation, connection recovery, and thread signal handling were follow-up checks.
- **P1** Implement the full path for one table in the same worker, from paired snapshot to CDC catch-up and Quack queries. Cover INSERT, UPDATE, DELETE, and rollback. Check results, output types, and `EXPLAIN` for mode off, rebuild in progress, missing mirror, RLS, revoked column privileges, and forced generic plans.
- **P2** Crash the worker before the DuckDB commit, between commit and slot acknowledgment, and after acknowledgment. Verify all rows are applied exactly once. Then test local standby rebuild, lag overflow, slot invalidation, and promotion.
- **Performance** Measure PostgreSQL queries, pg_duckdb Heap scans, and Prism columnar mirrors on representative data. Record initial copy throughput, CDC latency, WAL retention, and interference with transaction processing. The initial experiment did not collect performance benchmarks.

The experiment source and binaries were kept in an isolated directory. Repository implementation began from the scope above. The primary, standby, and standalone extension test instances were stopped.
