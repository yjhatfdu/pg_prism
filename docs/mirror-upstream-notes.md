# pg_prism 上游集成实验

[English](mirror-upstream-notes.en.md)

2026-11-26 · PostgreSQL 19.0 · macOS arm64

本文记录开发阶段对 PostgreSQL、DuckDB、Quack 和 pg_duckdb 的集成实验。[安装指南](install.zh.md) · [查询路由](query-routing.md)

pg_prism 的权威数据保留在 PostgreSQL Heap。每个启用镜像的 PG 数据库在每个节点上由**一个 PostgreSQL background worker 持有一个持久化 DuckDB 实例**。Worker 在这个实例中启动 Quack，并持有本地写连接。各 PG backend 为镜像查询建立 Quack 客户端连接，将完整分析 SQL 发到共享实例执行。普通会话走 PG，分析会话显式开启 `prism.enabled` 后才尝试路由。

写路径也在这个 worker 内。首次初始化从本地 Heap 的一致性快照批量导入，之后读本地 WAL 做逻辑解码，并用本地 DuckDB 写连接异步批量提交。物理复制传输 PG 数据，新热备到达一致状态后走同一初始化路径。全量重建用于初始化和失效恢复，在线查询和连续增量始终使用同一个共享实例。

```mermaid
flowchart LR
    PG["PG Heap 与 WAL"]
    B["PG backend<br/>检查权限、路由与转换 SQL"]
    subgraph W["PG background worker"]
        A["Heap 全量导入<br/>WAL 解码与批量写入"]
        Q["Quack 服务"]
        D[("共享 DuckDB 实例")]
        A -->|本地连接| D
        Q -->|在 worker 中执行完整查询| D
    end
    PG --> A
    B -->|Quack| Q
    Q -->|结果批次| B
    B -->|原生执行或回退| PG
```

## 版本和环境

| 组件 | 固定版本 | 本次用法 |
| --- | --- | --- |
| PostgreSQL | `19.0`，`REL_19_0` 对应 `5c839a2a08b9b87a349be97371fac6c5a2873b10` | 官方 tarball 校验 SHA-256 后源码编译。PGXS、主库、热备和独立 `pg_duckdb` 测试实例均用这一套二进制。 |
| pg_duckdb | `v1.2.2`，`4e921ffbe4a16b3caec6cf24ca0151fa9d88032d` | 用 PG 19.0 的 `pg_config` 编译原版扩展源码。该版本发布了 PG 19 构建。 |
| DuckDB | `v2.0.1`，`8d78114e90a53823803660bf821f6073ac87da8c` | 与 `pg_duckdb` 子模块提交一致。扩展使用官方已编译的 macOS arm64 动态库，文件并发实验使用同版本官方 CLI。 |

PostgreSQL 使用发布源码包 `postgresql-19.0.tar.bz2`，SHA-256 为 `a89fd70efbad6a08c7dbed8d4872e3af30170d9e5ca9dc7906523be95b4e692d`。编译配置为 `--prefix=<临时目录>/pg19 --without-readline --with-lz4 --with-zstd`。构建使用 Bison 3.8.2，并通过 `PKG_CONFIG_PATH` 定位 Homebrew 的 ICU、LZ4 和 Zstd。扩展用 PGXS 构建，将上游 Makefile 的动态库链接参数在命令行改为 macOS 的 `libc++`、LZ4 及官方 `libduckdb.dylib`，上游源码无改动。用 `initdb --no-locale -E UTF8` 初始化扩展测试数据库。 [PG 19.0 源码发布](https://www.postgresql.org/ftp/source/v19.0/) · [pg_duckdb v1.2.2](https://github.com/duckdb/pg_duckdb/releases/tag/v1.2.2) · [DuckDB v2.0.1](https://github.com/duckdb/duckdb/releases/tag/v2.0.1)

## 已验证

| 实验 | 观测 |
| --- | --- |
| PG 19.0 主库和热备导出快照 | 两边均通过 `CREATE_REPLICATION_SLOT ... LOGICAL pgoutput (SNAPSHOT 'export')` 获得 `consistent_point` 和快照名。同一行在导出后被更新或删除，另有一行被插入。导入快照的只读 `REPEATABLE READ` 事务仍读到原始两行。 |
| 快照与 CDC 衔接 | 主库与热备均通过 `pg_logical_slot_peek_binary_changes` 读到一组 `Begin → Relation → Update → Delete → Insert → Commit`。重复 peek 得到相同事件，回滚的插入未出现。消费后 `confirmed_flush_lsn` 推进，随后 peek 为空。热备用 `pg_basebackup` 建立物理复制，并开启了 `hot_standby_feedback`。 |
| PG 19.0 进程内解码初始化 | 临时 PGXS C 模块分别在主库和热备启动动态后台 worker。worker 调用槽和快照的内部 C 接口建立 `pgoutput` 临时槽，用同一个快照执行 SPI Heap 扫描，两个节点均得到两行。系统模块和扩展均使用原版 PG 19.0 编译。 |
| 未修改的 pg_duckdb | `CREATE EXTENSION pg_duckdb` 成功。默认 EXPLAIN 为 `Aggregate → Seq Scan`，开启 `duckdb.force_execution` 后为 `Custom Scan (DuckDBScan)`，其内部仍扫描 PostgreSQL 表。`COUNT` 和 `SUM` 在两条路径均得到 `2` 和 `5`。 |
| 缓存计划 | `force_generic_plan` 下先开启 `duckdb.force_execution` 并执行预备语句，再关闭开关。旧计划继续走 `DuckDBScan`，`DISCARD PLANS` 后才切回 `Seq Scan`。 |
| DuckDB 文件跨进程并发 | 写进程打开同一 `.duckdb` 文件时，另一个进程直接只读打开会因文件锁失败。Quack 让 PG 查询留在共享实例的进程内执行。 |
| Quack 2.0.1 独立实验 | DuckDB 进程同时持有写连接和只监听 loopback 的 Quack 服务。独立客户端在服务端提交前后分别读到 1 行、2 行，并通过 `CONNECT` 执行了带参数的 `PREPARE` / `EXECUTE`。 |
| PG 19.0 共享实例联通实验 | 临时 PGXS C worker 持有一个 DuckDB 文件并在其上启动 Quack。两个独立 PG backend 经原版 `pg_duckdb` 的 `duckdb.query` 调用 `quack_query`，在远端聚合。同一 worker 用 `pgoutput` 读取本地逻辑槽，通过 Appender 将一个 PG 事务里的 4 条插入批量提交，随后确认槽。两会话在 PG 源事务提交前均读到 0 行，提交并应用后读到 4 行、校验和 10。回滚的插入未出现，DuckDB 水位和 PostgreSQL 槽进度通过校验。 |
| SQL 语义差异 | PG 19.0 原生 `1/2` 为 `0`，DuckDB 2.0.1 原生结果为 `0.5`。上游 `pg_duckdb` 会做类型和表达式转换，本例的 `SUM(integer)` 通过扩展返回 PG `int8`。 |

真实热备在空闲时可能需要等待主库产生 running-transactions WAL 记录。本次测试用主库 `pg_log_standby_snapshot()` 触发。PG 19 支持 `wal_level=replica` 下随逻辑槽动态启用解码。本次固定 `wal_level=logical`，主从动态启停另行测试。 [PG 19 逻辑解码](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html) · [复制协议](https://www.postgresql.org/docs/19/protocol-replication.html) · [DuckDB 2.0 并发规则](https://duckdb.org/docs/2.0/connect/concurrency)

## 源码入口

| 模块 | 上游接口 |
| --- | --- |
| PG 快照与槽 | `CreateInitDecodingContext` → `DecodingContextFindStartpoint` → `SnapBuildInitialSnapshot` → `RestoreTransactionSnapshot`，参考 walsender 的 `SNAPSHOT 'use'` 分支 |
| PG CDC | `CreateDecodingContext`、`XLogReadRecord`、`LogicalDecodingProcessRecord`、`LogicalConfirmReceivedLocation`，参考 `pg_logical_slot_get_changes_guts` |
| 路由 | `DuckdbPlannerHook_Cpp`、`NeedsDuckdbExecution`、`ShouldTryToUseDuckdbExecution` |
| SQL 转换 | `DuckdbPrepare`、`pgduckdb_get_querydef` |
| 结果与执行 | `Duckdb_BeginCustomScan_Cpp`、`Duckdb_ExecCustomScan_Cpp`、上下游类型映射 |
| 全量导入 | `PostgresTableReader::InitUnsafe` 用 `GetActiveSnapshot()` 构建 `QueryDesc`，`PostgresScan` 将 tuple 转成列式数据 |

源码链接 [PG walsender](https://github.com/postgres/postgres/blob/5c839a2a08b9b87a349be97371fac6c5a2873b10/src/backend/replication/walsender.c#L1255) · [PG SQL 解码路径](https://github.com/postgres/postgres/blob/5c839a2a08b9b87a349be97371fac6c5a2873b10/src/backend/replication/logical/logicalfuncs.c#L99) · [规划 hook](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_hooks.cpp#L264) · [DuckDB prepare](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_planner.cpp#L180) · [CustomScan](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_node.cpp#L119) · [Heap 扫描器](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/scan/postgres_table_reader.cpp#L54)
