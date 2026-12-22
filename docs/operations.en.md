# Mirror operations

[中文](operations.md) · [Quick start](quickstart.md)

## Enable and disable a database

After PostgreSQL starts with the extensions preloaded, run `CREATE EXTENSION pg_prism CASCADE` in the target database and register a table with `prism.create_mirror(regclass)`. The database worker starts asynchronously once the first registration commits. Rolling back a registration cancels activation. Use the same SQL to activate more databases online. [SQL activation and defaults](install.md#activate-databases-through-sql)

All mirrors in one database share a worker, a DuckDB file named `prism_<database OID>.duckdb`, and a Quack listener with an automatically assigned port. Registrations, logical slots, applied WAL positions, rebuild requests, and status views are scoped to their database.

When the last mirror is deregistered, the worker releases its logical slot and waits for further registrations. `DROP EXTENSION pg_prism` waits for any active mirror metadata transaction in that database. For a database activated through SQL, committing the drop stops the worker and retains the local mirror file. Before dropping a database, you can drop the extension and check `pg_replication_slots` for slot release.

Automatic database activation manages the mirror worker lifecycle. Cost-based query routing is a separate experimental session option, and `prism.cost_based_routing` defaults to `off`. [Query routing](query-routing.en.md)

### DuckDB thread count

`prism.duckdb_threads` is an instance setting that each database worker applies to its DuckDB instance. The default `0` lets DuckDB select a thread count for its runtime environment. A positive integer sets the budget for each database. Workers share the host CPUs when multiple databases run concurrently.

```sql
ALTER SYSTEM SET prism.duckdb_threads = 6;
SELECT pg_reload_conf();
```

On reload, live workers adjust the count in place and keep their Quack listener, mirrors, and logical slot. Each worker logs the actual count at startup and after applying a change. Run `ALTER SYSTEM RESET prism.duckdb_threads` and reload to restore the default. [DuckDB configuration](https://duckdb.org/docs/2.0/configuration/overview)

## Status and disk usage

Mirror definitions live in `prism.mirrors` in the current database. Each node manages its own DuckDB files, logical slots, and scan progress.

```sql
SELECT source, state, snapshot_rows, snapshot_rows_estimate, snapshot_complete,
       sync_state, decoded_lsn, applied_lsn, source_wal_lsn, lag_bytes, node_role
FROM prism.status;
```

`snapshot_rows` counts the rows copied by the most recent full build. `snapshot_rows_estimate` comes from PostgreSQL statistics. Check `snapshot_complete` for scan completion and `state = 'ready'` for query readiness. `reason` explains the current state. `rebuild_pending` indicates that a local single-table rebuild is still pending. The primary measures lag against its WAL flush position, and a standby measures it against its replay position. The view also reports `worker_pid` and the applied `rebuild_generation`.

```sql
SELECT * FROM prism.node_status;
```

`prism.node_status` shows the local database's worker state, retained WAL, retention limit, retained bytes at the time of a pause, and latest worker error. `wal_limit_bytes` is NULL when the limit is disabled.

### DuckDB disk usage

```sql
SELECT database_name, database_bytes, wal_bytes, temp_bytes,
       total_bytes, allocated_bytes
FROM prism.disk_usage;

SELECT source, pg_size_pretty(checkpointed_data_bytes) AS checkpointed_data
FROM prism.table_disk_usage
ORDER BY checkpointed_data_bytes DESC NULLS LAST;
```

`prism.disk_usage` measures the current database's local DuckDB file, DuckDB WAL files (including checkpoint and recovery sidecars), and temporary spill files. The three component sizes and `total_bytes` use logical file length. `allocated_bytes` uses allocated blocks reported by the file system. The main file includes indexes, catalog metadata, and reusable free blocks. File usage remains available while the worker is paused. See `prism.node_status` for PostgreSQL WAL retention.

`checkpointed_data_bytes` estimates persisted column data as the number of distinct persistent blocks referenced by a table times the block size, including overflow blocks for large values. Several tables can claim the same block. Indexes, WAL, free blocks, and changes still in memory contribute only to the corresponding database-level categories. The table view samples storage through Quack without triggering a checkpoint. NULL means the table is unavailable for sampling, for example during initialization or a pause. Both views are restricted by default to the extension owner and superusers. [DuckDB storage information](https://duckdb.org/docs/2.0/configuration/pragmas)

## Restore and rebuild

Mirror sources are stored as `regclass`. A normal `pg_dump` includes registrations whose source tables still exist through the extension configuration table. `pg_restore` resolves source names to OIDs in the target database. With the extensions preloaded, restoring the registrations starts a worker, creates a local slot, and builds the DuckDB mirrors. [Enable pg_prism in PostgreSQL](install.md#enable-in-postgresql)

`prism.rebuild_mirror(regclass)` rebuilds the specified mirror on this node using the existing slot and Quack listener. Query the rebuilt mirror once `state = 'ready'` and `rebuild_pending = false`.

```sql
SELECT prism.rebuild_mirror('orders');
SELECT source, state, reason, rebuild_pending FROM prism.status;
```

Run the following on the primary to request a rebuild of all mirrors in the current database on the primary and its physical standbys. The request propagates through physical replication. The function returns the requested generation. On the node you want to query, wait until `prism.status.rebuild_generation` matches and the mirror is `ready`.

```sql
SELECT prism.rebuild_mirrors();
```

### Physical hot standby

Install and preload the matching extensions on each standby and enable `hot_standby_feedback`. A physical replication slot on the primary can preserve catalog rows needed by standby logical decoding during connection outages. After a standby replays registrations and activation metadata, its worker creates a local logical slot and builds mirrors from a matching Heap snapshot. The default mirror directory sits next to PGDATA, with DuckDB files maintained independently on each node. When a database is activated online on the primary, a running standby starts its own worker after replaying the registration. [PostgreSQL 19 standby logical decoding](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html#LOGICALDECODING-REPLICATION-SLOTS)

On PG 18, set `wal_level = logical` on the primary, restart it, and verify with `SHOW wal_level`. On PG 19, inspect the active level with `SHOW effective_wal_level`. With `wal_level = replica` on PG 19, loss of the last valid logical slot on the primary disables logical decoding and invalidates standby logical slots. Slot creation on an idle standby may stay in `building` until the primary writes the required running-transaction snapshot. Run `SELECT pg_log_standby_snapshot();` on the primary to provide it. After promotion, the worker rebuilds mirrors on the new WAL timeline. [PostgreSQL 18 WAL settings](https://www.postgresql.org/docs/18/runtime-config-wal.html) · [PostgreSQL 19 logical decoding](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html)

### Durable slots and WAL retention

When upgrading from 0.1.11 or earlier, install both the new `pg_prism` and the matching `pg_duckdb`, then restart PostgreSQL. Older mirrors can contain stale rows under a previous key or incorrect BC timestamps. On first startup each node keeps the registrations and rebuilds those mirrors once from the source tables. Allow time for full scans and WAL catch-up. Check for `ready` in `prism.status` before requiring mirror execution.

The slot is named `pg_prism_<database OID>` and becomes persistent after the initial snapshot commits in DuckDB. On restart, the worker verifies the cluster, node role, timeline, registrations, and slot position before reusing the mirror and resuming decoding. A missing or invalidated slot, a timeline change, or a mismatch between the mirror and source definitions triggers a new snapshot.

`prism.max_slot_wal_keep_size` defaults to `10GB`. Set it in `postgresql.conf` or through `ALTER SYSTEM`, then reload. Set `-1` to disable the check. Retained bytes are measured from the earliest WAL position required by the slot to the local flush position on the primary or replay position on a standby. Old transactions can also hold that position back. Above the limit, the worker persists a pause marker, drops its logical slot, and stops serving mirror queries. `prism.status.state` shows `paused`. Preferred mirror mode falls back to PostgreSQL. Required mirror mode raises an error. The pause persists across restarts. After adjusting configuration, run `SELECT prism.resume_mirrors();` on the paused node. This also works on read-only hot standbys, since it creates a local slot, takes a snapshot, and replays WAL on that node.

Node-local resume and single-table rebuild require a superuser. These requests are accepted asynchronously through PostgreSQL shared memory. Restarting PostgreSQL clears any queued requests. You can submit a new resume request for a node that remains paused.

```sql
ALTER SYSTEM SET prism.max_slot_wal_keep_size = '20GB';
SELECT pg_reload_conf();

SELECT slot_name, restart_lsn, confirmed_flush_lsn, wal_status, safe_wal_size,
       pg_wal_lsn_diff(CASE WHEN pg_is_in_recovery() THEN pg_last_wal_replay_lsn()
                           ELSE pg_current_wal_flush_lsn() END, restart_lsn) AS retained_wal_bytes
FROM pg_replication_slots
WHERE plugin = 'pg_prism' AND database = current_database();
```

This query estimates retention from the current `restart_lsn`. The worker also accounts for the slot's most recently persisted position. Prism checks at WAL processing batch boundaries. Retention can exceed the limit while the worker is down or during a long scan. PostgreSQL's instance-level `max_slot_wal_keep_size` provides a checkpoint-time limit on replication slots, including when the worker is down. `safe_wal_size` reflects the PostgreSQL limit. The size of `pg_wal` also depends on other slots, archiving, and PostgreSQL WAL retention policy.

### PostgreSQL shutdown

With `smart` or `fast` shutdown, the worker closes Quack and the local DuckDB connection. On startup, it replays any batch that had yet to commit in DuckDB from the durable slot. An `immediate` shutdown skips orderly cleanup. PostgreSQL and DuckDB recover their own WAL at startup, then the worker resumes from the applied position committed in DuckDB. Use `test/durable_slot.py` to check these modes.

## CDC batching and source table DDL

By default the worker commits buffered changes when it reaches the WAL end observed for the current pass. It also commits once the pending key count reaches `prism.batch_rows`, or `prism.flush_ms` elapses after the first committed mirror change enters the batch. Set `prism.flush_at_wal_end = off` to hold an incomplete batch at WAL end, waiting for more changes or the deadline. During this window the worker checks for WAL at most once per 5 ms and shortens the last wait to the remaining time. When idle it checks at `prism.poll_ms` intervals. With `prism.flush_ms = 0`, it commits after reading the first source transaction with mirror changes.

Changes are grouped by source table OID and primary key, keeping the final state of each key. Each pass reads up to 4,096 WAL records and checks the row and time thresholds between whole records. A commit record can carry the changes of a large transaction. When the batch exceeds one million keys, the worker rebuilds from a fresh snapshot. All mirror changes in a batch and the common `applied_lsn` commit together in DuckDB before the PostgreSQL slot is acknowledged. `prism.flush_ms` bounds the collection window. Visibility also depends on WAL discovery, decoding, and the DuckDB write.

Each table chooses its write statement based on the operations decoded for that batch. Insert-only batches use `INSERT … SELECT`, and delete-only batches use `DELETE … USING`. Update and mixed batches use `MERGE` on the full primary key and update only non-key columns. A delete followed by an insert of the same key is a mixed batch. Mirror updates treat `+0.0` and `-0.0` as equal for `real` and `double precision`. If only the sign changes, the mirror may retain the previous sign. PostgreSQL's `DEBUG1` logs show the write method for each mirror batch. [CDC batch regression](../test/cdc_batch.py)

The worker binds source tables by PostgreSQL OID. The mirror tables are named `prism_mirror.r_<oid>`. `prism.create_mirror(regclass)` validates and registers the table. The worker takes column names, types, `NOT NULL` constraints, and the primary key from the PostgreSQL catalog, scans the Heap under a PostgreSQL snapshot, and loads rows through the DuckDB Appender. The mirror allocates columns according to the source definition and uses the PostgreSQL Heap limit. A regular PG 19 table supports up to 1,600 columns, subject to the maximum tuple size. [PostgreSQL 19 limits](https://www.postgresql.org/docs/19/limits.html) · [Wide table regression](../test/wide_tables.py)

Sources use the default replica identity and a non-deferrable primary key. Supported key types include `smallint`, `integer`, `bigint`, `text`, `varchar`, and `uuid`. They can be mixed in composite keys. String keys require deterministic collations. CDC groups by the full key. Updating any primary key column records a delete of the old key and a write of the new key.

For each update or delete, the worker checks the replica identity in effect at the time of the change. If the default identity did not cover the entire mirror key or a delete lacks the old row, the worker rebuilds only that table. This check still applies if the same transaction restores the original key before commit.

Initialization currently scans Heap rows and batches inserts through the Appender in the worker process, with no libpq or Quack round trips. The PostgreSQL 19.0 experiment validated a parallel snapshot import and CDC continuity using DuckDB's `postgres` extension on the primary and physical hot standby. The pg_duckdb in-process scanner can also reuse an active PostgreSQL snapshot for future parallel and vectorized load experiments. [Scanner experiment and throughput](initialization-postgres-experiment.en.md) · [pg_duckdb scanner](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/scan/postgres_table_reader.cpp#L77)

Supported column types include Boolean, all three integer widths, floating point, text, `varchar`, UUID, date, timestamp, and timestamp with time zone. `numeric(p,s)` maps to DuckDB `DECIMAL` of the same precision and scale for `p <= 38` and `0 <= s <= p`. A table with `NaN` is marked `invalid`. After correcting its data, trigger a single-table rebuild. Generated columns are outside the current scope. PostgreSQL evaluates source defaults and the worker copies their stored values to the read-only mirror.

`timestamp` and `timestamptz` support BC dates and both infinities. Finite values must be earlier than `294247-01-01 00:00:00`, using UTC for `timestamptz`. An out-of-range value marks only that table `invalid` with reason `source_data_not_representable`.

| PostgreSQL operation | pg_prism behavior |
| --- | --- |
| `DELETE FROM` | Decode the committed old key and delete by key in the DuckDB batch. |
| `TRUNCATE` | Decode the committed truncate and clear the corresponding mirror. Apply later row changes in the same source transaction in order. |
| `ALTER TABLE` | Update `prism.mirrors.schema_revision` transactionally. Apply supported renames, column adds and drops, removal of `NOT NULL`, and changes between text types with compatible DuckDB mappings. This includes constant defaults PostgreSQL stores as missing values. A Heap rewrite or primary key change rebuilds the affected mirror with its new schema. An unmappable table is marked `invalid` and is rebuilt when it becomes compatible again. |
| `DROP TABLE` | Drop the corresponding DuckDB table after the source commit. Other mirrors remain available through the shared listener. The old OID stays registered as `invalid` until it is removed with `prism.drop_mirror(oid)`. |

Registration and structural changes requiring a rescan affect only their target tables. The worker uses single-table snapshot visibility to skip WAL changes already included in the copy, keeping the existing slot. The affected mirrors stop providing new read endpoints while syncing schema, copying, and catching up. The remaining mirrors can still be queried through Quack. Large snapshots run on the same worker and can delay CDC processing. The worker rescans a table if a change arrives without the contents of an unchanged TOAST field.

## Regression checks

An assertion-enabled PostgreSQL 19.0 `pg_dump` can fail in `DOTypeNameCompare` even with only `pg_duckdb` installed. For dump and restore tests on this version, use a release build of the same `pg_dump` version.

Run isolated-cluster checks from the repository root after installation. `test/sql_activation.py` uses `wal_level = logical` on PG 18 and the default WAL settings on PG 19. It checks online activation of two databases, restart recovery, dump and restore, extension removal, and online discovery on physical hot standby.

```sh
python3 test/smoke.py --pg-bin /path/to/pg19/bin \
  --duckdb-extension-dir /path/to/duckdb-extensions
python3 test/multi_database.py --pg-bin /path/to/pg19/bin
python3 test/sql_activation.py --pg-bin /path/to/pg19/bin
python3 test/storage.py --pg-bin /path/to/pg19/bin
python3 test/recovery.py --pg-bin /path/to/pg19/bin \
  --duckdb-extension-dir /path/to/duckdb-extensions
python3 test/durable_slot.py --pg-bin /path/to/pg19/bin \
  --duckdb-extension-dir /path/to/duckdb-extensions
python3 test/ddl.py --pg-bin /path/to/pg19/bin \
  --duckdb-extension-dir /path/to/duckdb-extensions
python3 test/primary_keys.py --pg-bin /path/to/pg19/bin \
  --duckdb-extension-dir /path/to/duckdb-extensions
python3 test/routing.py --pg-bin /path/to/pg19/bin \
  --duckdb-extension-dir /path/to/duckdb-extensions
python3 test/application.py --pg-bin /path/to/pg19/bin \
  --duckdb-extension-dir /path/to/duckdb-extensions
```
