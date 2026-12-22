# 镜像运维

[English](operations.en.md) · [快速开始](quickstart.zh.md)

## 按库启用和停用

实例启动时预加载扩展后，在目标库执行 `CREATE EXTENSION pg_prism CASCADE`，再用 `prism.create_mirror(regclass)` 登记表。首张镜像登记提交后异步启动该库的 worker，回滚的登记不会触发启动。其他数据库可以用相同的 SQL 在线启用。[SQL 启用与默认值](install.zh.md#通过-sql-按库启用)

同库的镜像共享 worker、DuckDB 文件 `prism_<数据库 OID>.duckdb` 和一个自动分配端口的 Quack 服务。镜像登记、逻辑槽、同步水位、重建请求和状态视图都按数据库隔离。

取消最后一张镜像登记后，worker 释放逻辑槽并等待后续登记。`DROP EXTENSION pg_prism` 会等待当前库 worker 完成正在进行的镜像元数据事务。对于通过 SQL 启用的数据库，卸载提交后，worker 停止，逻辑槽释放，本地镜像文件保留。删除数据库前可先卸载扩展，并通过 `pg_replication_slots` 确认对应的槽已经释放。

按库自动启用管理镜像 worker 的生命周期。按代价自动选路是独立的试验性会话选项，`prism.cost_based_routing` 默认 `off`。[查询路由](query-routing.md)

### DuckDB 线程数

`prism.duckdb_threads` 是实例设置，各数据库的镜像 worker 分别把它应用到自己的 DuckDB。默认 `0` 让 DuckDB 按运行环境选择线程数。正整数指定每库的线程预算。多库并行运行时共享宿主 CPU。

```sql
ALTER SYSTEM SET prism.duckdb_threads = 6;
SELECT pg_reload_conf();
```

已运行的 worker 在处理配置重载时原地调整线程数，继续使用现有 Quack 服务、镜像和逻辑槽。worker 在启动和应用变更后记录本库实际的 DuckDB 线程数。`ALTER SYSTEM RESET prism.duckdb_threads` 后再次 reload 可恢复默认行为。 [DuckDB 配置说明](https://duckdb.org/docs/2.0/configuration/overview)

## 状态与磁盘用量

镜像定义放在当前数据库的 `prism.mirrors`。DuckDB 文件、逻辑槽和扫描进度由各节点本地管理。

```sql
SELECT source, state, snapshot_rows, snapshot_rows_estimate, snapshot_complete,
       sync_state, decoded_lsn, applied_lsn, source_wal_lsn, lag_bytes, node_role
FROM prism.status;
```

`snapshot_rows` 是最近一次全量构建已复制的行数，`snapshot_rows_estimate` 来自 PG 统计信息。是否完成扫描看 `snapshot_complete`，是否可查询看 `state = 'ready'`。`reason` 解释当前状态，`rebuild_pending` 表示本地单表重建尚未完成。主库以 WAL flush 位置衡量延迟，备库以本地 WAL replay 位置衡量延迟。视图还提供 `worker_pid` 和已采用的 `rebuild_generation`。

```sql
SELECT * FROM prism.node_status;
```

`prism.node_status` 显示本节点当前库的 worker 状态、槽保留量、WAL 上限、触发暂停时的保留量及最近一次 worker 错误。WAL 上限停用时，`wal_limit_bytes` 为空。

### DuckDB 磁盘用量

```sql
SELECT database_name, database_bytes, wal_bytes, temp_bytes,
       total_bytes, allocated_bytes
FROM prism.disk_usage;

SELECT source, pg_size_pretty(checkpointed_data_bytes) AS checkpointed_data
FROM prism.table_disk_usage
ORDER BY checkpointed_data_bytes DESC NULLS LAST;
```

`prism.disk_usage` 读取本节点本库的 DuckDB 主文件、DuckDB WAL（含检查点和恢复用的 WAL 文件）及临时溢写文件。前三项及 `total_bytes` 基于文件逻辑长度，`allocated_bytes` 取文件系统报告的已分配块大小。DuckDB 主文件包含索引、目录元数据和可复用空闲块。worker 暂停时仍可查看文件用量。PG 自身的 WAL 保留量见 `prism.node_status`。

`checkpointed_data_bytes` 按镜像表引用的不同持久化数据块数量乘以块大小估算，包含大字段引用的额外块。统计范围是已落盘的数据列。共享块可能计入多张表，索引、WAL、空闲块和尚未落盘的变更仅在相应的总体口径体现。表级查询通过 Quack 读取现有存储信息，不触发 checkpoint。返回 NULL 表示该表当前无法取样，例如镜像尚未就绪或 worker 已暂停。这两个视图默认仅对扩展所有者和超级用户开放。[DuckDB 存储信息](https://duckdb.org/docs/2.0/configuration/pragmas)

## 还原与重建

镜像源表以 `regclass` 记录。正常 `pg_dump` 会通过扩展配置表导出仍存在的源表登记，`pg_restore` 因而可以按关系名解析到目标库的 OID。目标实例预加载扩展后，还原镜像登记会启动 worker、创建本地槽并构建 DuckDB 镜像。[启用 pg_prism](install.zh.md#启用-postgresql)

`prism.rebuild_mirror(regclass)` 只重建本节点的指定表，沿用现有槽和 Quack 服务。等该表 `state = 'ready'` 且 `rebuild_pending = false` 后可以使用重建后的镜像。

```sql
SELECT prism.rebuild_mirror('orders');
SELECT source, state, reason, rebuild_pending FROM prism.status;
```

需要在主库及物理备库重新初始化当前库的全部镜像时，在主库执行以下命令。请求随物理复制传播。函数返回请求代数，等目标节点的 `prism.status.rebuild_generation` 匹配且镜像为 `ready` 后查询。

```sql
SELECT prism.rebuild_mirrors();
```

### 物理热备

在每个备库节点安装并预加载配套扩展，开启 `hot_standby_feedback`。主库上的物理复制槽可在连接中断期间保留备库逻辑解码所需的目录行。备库重放镜像登记及启用信息后，由本地 worker 创建逻辑槽并使用配对的 Heap 快照构建镜像。默认镜像目录位于 PGDATA 旁，DuckDB 文件由各节点独立维护。主库在线启用新数据库后，已运行的备库也会在重放登记后启动该库的 worker。[PG 19 备库逻辑解码](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html#LOGICALDECODING-REPLICATION-SLOTS)

PG 18 主库需要设置 `wal_level = logical` 并重启，可用 `SHOW wal_level` 确认。PG 19 可用 `SHOW effective_wal_level` 检查当前级别。PG 19 主库采用 `wal_level = replica` 时，最后一个有效逻辑槽被删除或失效会关闭逻辑解码，并使备库上的逻辑槽失效。主库空闲时，备库建槽可能一直处于 `building`，可在主库运行 `SELECT pg_log_standby_snapshot();` 提供所需的运行中事务信息。备库提升后，worker 在新 WAL 时间线上重新建立镜像。[PG 18 WAL 配置](https://www.postgresql.org/docs/18/runtime-config-wal.html) · [PG 19 逻辑解码行为](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html)

### 持久槽和 WAL 上限

从 0.1.11 或更早版本升级时，请同时安装新版 `pg_prism` 和配套的 `pg_duckdb`，然后重启 PostgreSQL。旧镜像可能含有多余的旧主键行或错误的公元前时间戳。首次启动时，每个节点保留登记并从源表全量重建一次旧镜像。请预留扫描和追赶 WAL 的时间，在 `prism.status` 确认镜像恢复为 `ready` 后再使用严格镜像模式。

槽名为 `pg_prism_<数据库 OID>`，首次快照在 DuckDB 提交后才将槽持久化。重启时，worker 核对集群、角色、WAL 时间线、镜像登记及槽位置，匹配后保留 DuckDB 镜像并继续解码。槽丢失或失效、时间线变化、镜像与源定义不匹配等情况会触发重新取快照。

`prism.max_slot_wal_keep_size` 默认 `10GB`，可在 `postgresql.conf` 或用 `ALTER SYSTEM` 修改并 reload，`-1` 关闭此检查。主库取本地已刷盘位置，备库取本地已重放位置，减去槽仍需要的最早 WAL 位置。旧事务也可能使该位置无法推进。超过上限后，worker 持久化暂停状态、删除自己的逻辑槽并关闭镜像查询路由。此时 `prism.status.state` 显示 `paused`。优先镜像模式回退到 PostgreSQL，严格镜像模式返回错误。暂停跨重启保留。调整配置后，在发生暂停的节点执行 `SELECT prism.resume_mirrors();`。只读热备也可执行，worker 只在本节点建槽、取快照和追赶 WAL。

节点本地恢复和单表重建仅限超级用户。两条命令异步提交到 PG 共享内存，接受后即生效。PostgreSQL 整体重启会清空尚未执行的请求，仍处于暂停的节点可以再次提交恢复请求。

```sql
ALTER SYSTEM SET prism.max_slot_wal_keep_size = '20GB';
SELECT pg_reload_conf();

SELECT slot_name, restart_lsn, confirmed_flush_lsn, wal_status, safe_wal_size,
       pg_wal_lsn_diff(CASE WHEN pg_is_in_recovery() THEN pg_last_wal_replay_lsn()
                           ELSE pg_current_wal_flush_lsn() END, restart_lsn) AS retained_wal_bytes
FROM pg_replication_slots
WHERE plugin = 'pg_prism' AND database = current_database();
```

查询给出基于当前 `restart_lsn` 的估算。Worker 还会考虑槽最近一次落盘的位置。Prism 在处理 WAL 的批次边界检查，停运期间和一次长时间扫描内可能超过配置值。PostgreSQL 的实例级 `max_slot_wal_keep_size` 可在 worker 停运期间兜底，它在 checkpoint 时检查，适用于实例上的复制槽。`safe_wal_size` 反映该原生限制。整个 `pg_wal` 目录的大小还受其他槽、归档及 PostgreSQL 自身的 WAL 保留策略影响。

### PostgreSQL 停机

正常 `smart` 或 `fast` 停机时，worker 关闭 Quack 和本地 DuckDB 连接，尚未提交到 DuckDB 的批次在下次启动后从持久槽重放。`immediate` 停机会跳过正常清理，重启时 PostgreSQL 和 DuckDB 各自恢复 WAL，再通过 DuckDB 已提交的水位续传。三个模式可用 `test/durable_slot.py` 验证。

## CDC 批次和源表 DDL

默认在读到本轮观察到的 WAL 末尾时立即提交已有变更。待写主键数达到 `prism.batch_rows`，或距第一笔已提交镜像变更进入批次已过 `prism.flush_ms`，也会触发提交。设 `prism.flush_at_wal_end = off` 可在到达 WAL 末尾后保留未满批次，等待后续变更或超时。这个窗口内至多每 5 ms 查一次新 WAL，并按剩余时间收短等待。空闲时按 `prism.poll_ms` 检查。`prism.flush_ms = 0` 会在读到第一个有镜像变更的源事务后立即提交。

批次按源表 OID 和主键合并，只保留每个键的最终状态。每轮最多扫描 4096 条 WAL 记录，行数和时间边界均在完整 WAL 记录之间检查。一条提交记录可能携带整个大事务。超过 100 万待写主键时 worker 会从新快照重建。各表的镜像变更和共享 `applied_lsn` 在同一个 DuckDB 事务提交，再确认 PostgreSQL 逻辑槽。`prism.flush_ms` 约束收集时间，提交到可见还包括发现 WAL、解码及 DuckDB 写入。

每张表按本批解码出的操作选择写入语句。纯插入用 `INSERT … SELECT`，纯删除用 `DELETE … USING`。更新和混合批次按完整主键执行 `MERGE`，只更新非主键列。同一主键先删再插属于混合批次。镜像更新将 `real` 和 `double precision` 的 `+0.0` 与 `-0.0` 视为同一数值，只改变零的符号时镜像可能保留原来的符号。开启 PostgreSQL 的 `DEBUG1` 日志可查看每张镜像的批次写入方式。[CDC 批次回归](../test/cdc_batch.py)

Worker 根据 PostgreSQL OID 绑定源表，每张镜像的内部名称为 `prism_mirror.r_<oid>`。`prism.create_mirror(regclass)` 校验并登记表，worker 从 PG 目录生成列名、类型、`NOT NULL` 和主键，用 PG 快照直接扫描 Heap 并通过 DuckDB Appender 导入。镜像按源表定义分配列，遵循 PostgreSQL Heap 的上限。PG 19 普通表最多 1,600 列，仍受单条元组大小限制。[PostgreSQL 19 限制](https://www.postgresql.org/docs/19/limits.html) · [宽表回归](../test/wide_tables.py)

源表使用默认 replica identity 和不可延迟的主键。主键支持 `smallint`、`integer`、`bigint`、`text`、`varchar` 和 `uuid`，可混合组成复合键。字符串键须使用确定性排序规则。CDC 按完整主键合批，UPDATE 改动任一键列时记录旧键删除和新键写入。

解码每次更新和删除时，worker 检查变更当时的复制标识。如果默认复制标识未覆盖完整镜像主键，或删除缺少旧行，worker 会单独重建该表。即使同一事务在提交前恢复了原主键，这项检查仍然生效。

当前初始化按行读取 Heap，由 Appender 在 worker 内批量写入，没有 libpq 或 Quack 往返。PG 19.0 实验构建已通过 DuckDB `postgres` 扩展的并行快照导入和 CDC 校验，覆盖主库及物理热备。`pg_duckdb` 的进程内扫描器也能沿用活动 PG 快照，可用于后续并行扫描和向量化导入实验。[Scanner 实验和吞吐结果](initialization-postgres-experiment.md) · [pg_duckdb 扫描器](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/scan/postgres_table_reader.cpp#L77)

支持的列类型包括布尔、三种整数、浮点、文本、`varchar`、UUID、日期、时间戳和带时区时间戳。`numeric(p,s)` 映射到同精度的 DuckDB `DECIMAL`，要求 `p <= 38` 且 `0 <= s <= p`。含 `NaN` 的表标为 `invalid`，数据修正后触发单表重建。生成列仍属后续范围。PG 默认值由源表求值并作为行数据复制，镜像用于查询。

`timestamp` 和 `timestamptz` 支持公元前时间及正负无穷。有限值必须早于 `294247-01-01 00:00:00`，带时区的值按 UTC 判断。越界时只有该表标为 `invalid`，原因是 `source_data_not_representable`。

| PostgreSQL 操作 | pg_prism 行为 |
| --- | --- |
| `DELETE FROM` | 解码已提交的旧主键，在 DuckDB 批次内按键删除。 |
| `TRUNCATE` | CDC 解码已提交的清空操作，只清空对应 DuckDB 镜像。原事务里的后续行变更按顺序应用。 |
| `ALTER TABLE` | 事务性地更新 `prism.mirrors.schema_revision`。对支持的列重命名、增删列、移除非空约束及与 DuckDB 类型映射兼容的文本类型变化，直接修改镜像结构。支持 PostgreSQL 用缺失值保存的常量默认值。堆重写、主键变更等操作按新结构只重建受影响的镜像。结构不可映射时标为 `invalid`，恢复兼容后重建该表。 |
| `DROP TABLE` | 源端提交后，worker 直接删除对应 DuckDB 镜像表，其他镜像仍由同一服务提供查询。旧 OID 的登记保留为 `invalid`，可用 `prism.drop_mirror(oid)` 清除。 |

新增和需要重扫的结构同步只扫描受影响的表。Worker 用单表快照的事务可见性过滤已包含的 WAL 变更，沿用已有逻辑槽。受影响的镜像在结构同步、复制和追赶时暂缓发放新的读入口，其他镜像继续由共享 Quack 查询。大表复制仍由同一个 worker 执行，因此复制期间可能累积 CDC 待处理 WAL。收到缺少未改动 TOAST 列内容的变更时，worker 会重扫该表。

## 回归检查

PG 19.0 开启断言构建的 `pg_dump` 在仅安装 `pg_duckdb` 时也可能触发 `DOTypeNameCompare` 断言。上述版本的备份恢复测试请使用同版本的发布版 `pg_dump`。

安装完成后可在仓库根目录运行隔离集群验收。`test/sql_activation.py` 在 PG 18 上设置 `wal_level = logical`，在 PG 19 上使用默认 WAL 配置，验证双库在线启用、重启恢复、dump/restore、卸载清理和物理热备在线发现。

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
