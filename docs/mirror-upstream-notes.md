# pg_prism 预研记录

[English](mirror-upstream-notes.en.md)

2026-11-26 · PostgreSQL 19.0 · macOS arm64

本文记录最初的联通实验和当时规划的实现范围。当前版本的安装、SQL 在线启用和使用限制见 [README](../README.zh.md)、[安装指南](install.zh.md) 和 [查询路由](query-routing.md)。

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

PostgreSQL 使用发布源码包 `postgresql-19.0.tar.bz2`，SHA-256 为 `a89fd70efbad6a08c7dbed8d4872e3af30170d9e5ca9dc7906523be95b4e692d`。编译配置为 `--prefix=<临时目录>/pg19 --without-readline --with-lz4 --with-zstd`。本机通过 `PKG_CONFIG_PATH` 找到 Homebrew ICU、LZ4、Zstd，并使用 Bison 3.8.2。扩展用 PGXS 构建，将上游 Makefile 的动态库链接参数在命令行改为 macOS 的 `libc++`、LZ4 及官方 `libduckdb.dylib`，上游源码无改动。用 `initdb --no-locale -E UTF8` 初始化扩展测试数据库。 [PG 19.0 源码发布](https://www.postgresql.org/ftp/source/v19.0/) · [pg_duckdb v1.2.2](https://github.com/duckdb/pg_duckdb/releases/tag/v1.2.2) · [DuckDB v2.0.1](https://github.com/duckdb/duckdb/releases/tag/v2.0.1)

原对话里链接的 Markdown 附件未出现在本地工作区或可读取的附件清单中。需求范围以「介绍改进」对话正文为依据。

## 已验证

| 实验 | 观测 |
| --- | --- |
| PG 19.0 主库和热备导出快照 | 两边均通过 `CREATE_REPLICATION_SLOT ... LOGICAL pgoutput (SNAPSHOT 'export')` 获得 `consistent_point` 和快照名。同一行在导出后被更新或删除，另有一行被插入。导入快照的只读 `REPEATABLE READ` 事务仍读到原始两行。 |
| 快照与 CDC 衔接 | 主库与热备均通过 `pg_logical_slot_peek_binary_changes` 读到一组 `Begin → Relation → Update → Delete → Insert → Commit`。重复 peek 得到相同事件，回滚的插入未出现。消费后 `confirmed_flush_lsn` 推进，随后 peek 为空。热备用 `pg_basebackup` 建立物理复制，并开启了 `hot_standby_feedback`。 |
| PG 19.0 进程内解码初始化 | 临时 PGXS C 模块分别在主库和热备启动动态后台 worker。worker 调用槽和快照的内部 C 接口建立 `pgoutput` 临时槽，用同一个快照执行 SPI Heap 扫描，两个节点均得到两行。系统模块和扩展均使用原版 PG 19.0 编译。 |
| 未修改的 pg_duckdb | `CREATE EXTENSION pg_duckdb` 成功。默认 EXPLAIN 为 `Aggregate → Seq Scan`，开启 `duckdb.force_execution` 后为 `Custom Scan (DuckDBScan)`，其内部仍扫描 PostgreSQL 表。`COUNT` 和 `SUM` 在两条路径均得到 `2` 和 `5`。 |
| 缓存计划 | `force_generic_plan` 下先开启 `duckdb.force_execution` 并执行预备语句，再关闭开关。旧计划继续走 `DuckDBScan`，`DISCARD PLANS` 后才切回 `Seq Scan`。`prism.enabled` 需要自己的失效策略和执行期校验。 |
| DuckDB 文件跨进程并发 | 写进程打开同一 `.duckdb` 文件时，另一个进程直接只读打开会因文件锁失败。Quack 让 PG 查询留在共享实例的进程内执行。 |
| Quack 2.0.1 独立实验 | DuckDB 进程同时持有写连接和只监听 loopback 的 Quack 服务。独立客户端在服务端提交前后分别读到 1 行、2 行，并通过 `CONNECT` 执行了带参数的 `PREPARE` / `EXECUTE`。 |
| PG 19.0 共享实例联通实验 | 临时 PGXS C worker 持有一个 DuckDB 文件并在其上启动 Quack。两个独立 PG backend 经原版 `pg_duckdb` 的 `duckdb.query` 调用 `quack_query`，在远端聚合。同一 worker 用 `pgoutput` 读取本地逻辑槽，通过 Appender 将一个 PG 事务里的 4 条插入批量提交，随后确认槽。两会话在 PG 源事务提交前均读到 0 行，提交并应用后读到 4 行、校验和 10。回滚的插入未出现，DuckDB 水位和 PostgreSQL 槽进度通过校验。 |
| SQL 语义差异 | PG 19.0 原生 `1/2` 为 `0`，DuckDB 2.0.1 原生结果为 `0.5`。上游 `pg_duckdb` 会做类型和表达式转换，本例的 `SUM(integer)` 通过扩展返回 PG `int8`。Prism 仍须对支持的表达式逐项与 PG 做差分验证。 |

真实热备在空闲时可能需要等待主库产生 running-transactions WAL 记录。本次测试用主库 `pg_log_standby_snapshot()` 触发。PG 19 支持 `wal_level=replica` 下随逻辑槽动态启用解码。本次固定 `wal_level=logical`，主从动态启停另行测试。 [PG 19 逻辑解码](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html) · [复制协议](https://www.postgresql.org/docs/19/protocol-replication.html) · [DuckDB 2.0 并发规则](https://duckdb.org/docs/2.0/connect/concurrency)

## 源码入口

| 模块 | 可复用的入口 | Prism 要验证的行为 |
| --- | --- | --- |
| PG 快照与槽 | `CreateInitDecodingContext` → `DecodingContextFindStartpoint` → `SnapBuildInitialSnapshot` → `RestoreTransactionSnapshot`，参考 walsender 的 `SNAPSHOT 'use'` 分支 | worker 在取得任何普通事务快照之前完成初始化。扫描使用这个快照，记录同一逻辑槽的一致起点。 |
| PG CDC | `CreateDecodingContext`、`XLogReadRecord`、`LogicalDecodingProcessRecord`、`LogicalConfirmReceivedLocation`，参考 `pg_logical_slot_get_changes_guts` | 读取端以主库 flush 或热备 replay 为边界。处理完整事务、空闲 WAL、`ERROR` 清理和 worker 重启。联通实验采用 SQL peek 并在提交后推进，正式消费使用持有解码上下文的 worker 循环。 |
| 路由 | `DuckdbPlannerHook_Cpp`、`NeedsDuckdbExecution`、`ShouldTryToUseDuckdbExecution` | 第一版保留上游已有 DuckDB 查询语义。Prism 只为显式开启且所有源表均符合条件的查询选择镜像，其他普通查询保留原生 PG 路径。 |
| SQL 转换 | `DuckdbPrepare`、`pgduckdb_get_querydef` | 保留原始 Query 的 PG 权限语义，通过 Relation OID 映射到共享 DuckDB 内部表名。PG backend 通过专用 Quack 客户端连接将完整 SQL 交给远端执行。 |
| 结果与执行 | `Duckdb_BeginCustomScan_Cpp`、`Duckdb_ExecCustomScan_Cpp`、上下游类型映射 | 接入 Quack 的远端 prepare、参数绑定、结果批次与取消。用 PG 原生查询的输出描述作为契约，执行前复查代、权限和数据新鲜度。上游运行时 re-prepare 失败会报错，Prism 需要自己的回退路径。 |
| 全量导入 | `PostgresTableReader::InitUnsafe` 用 `GetActiveSnapshot()` 构建 `QueryDesc`，`PostgresScan` 将 tuple 转成列式数据 | P1 先用同一 PG worker 线程扫描和批量导入。复用扫描器时要覆盖 C++ 异常与 PG `ERROR`、取消信号、并行扫描及资源释放。 |

源码链接 [PG walsender](https://github.com/postgres/postgres/blob/5c839a2a08b9b87a349be97371fac6c5a2873b10/src/backend/replication/walsender.c#L1255) · [PG SQL 解码路径](https://github.com/postgres/postgres/blob/5c839a2a08b9b87a349be97371fac6c5a2873b10/src/backend/replication/logical/logicalfuncs.c#L99) · [规划 hook](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_hooks.cpp#L264) · [DuckDB prepare](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_planner.cpp#L180) · [CustomScan](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/pgduckdb_node.cpp#L119) · [Heap 扫描器](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/src/scan/postgres_table_reader.cpp#L54)

## 当时规划的第一版范围

### Worker、全量构建与增量写入

- 每个数据库先支持一张普通、持久化且有主键的 Heap 表。`prism.create_mirror(regclass)` 在 PG 保存定义，worker 将 DuckDB 文件放到 PGDATA 外的节点本地目录。热备可以从复制过来的定义启动 worker，本地就绪状态由节点自己维护。启动、重建和追赶期间，相关查询走 Heap。
- 用同一持久逻辑槽导出的快照扫描 Heap，在 worker 内将列批量导入同一个 DuckDB 实例。全量完成后解码初始化期间累积的 WAL，追上允许的延迟才进入 `READY`。保存系统标识、数据库 OID、WAL timeline、镜像代、源 schema 指纹和连续应用水位。
- CDC 按完整 PG 事务聚合到有大小和时间上限的批次。用 Appender 或 `DataChunk` 批量写入，更新与删除先验证按主键对 staging 批次做集合式 DML，保留同键变更顺序和 PG 事务边界。DuckDB 一个事务同时提交镜像变更与已应用的 end LSN，提交成功后确认 PG 槽。重启按持久水位去重，槽领先、失效或历史分叉时重建。 [DuckDB Appender](https://duckdb.org/docs/2.0/clients/c/appender)
- 区分扫描新鲜度、已提交镜像事务的水位和已消费的连续 WAL 水位。空闲时，仅在可以证明整段 WAL 已完整处理的条件下推进覆盖水位。热备以本地 replay 位置为比较基准。压测长快照对 WAL 保留、目录清理和主库 VACUUM 的影响。
- 首批 CDC 用例包含主键更新、TOAST 未改变列、回滚、跨表事务和重复投递。`TRUNCATE` 需要处理或触发失效。DDL、权限改变、表重写和槽失效需要各自可靠的失效来源。PG 逻辑复制协议会报告关系描述，但只靠下一个 DML 携带的描述不能及时发现所有 DDL。 [PG 19 逻辑复制限制](https://www.postgresql.org/docs/19/logical-replication-restrictions.html)

### Quack 查询路由

- 路由先覆盖顶层、单表、无显式事务块的只读 SELECT，用小型 SQL 和数据类型白名单定义可下推范围。查询中的关系解析和原 PG 表/列权限检查在 backend 完成。RLS 表、锁定读、系统字段和混合查询回到 PG。
- 由专用连接向 Quack 投递完整 SQL，使扫描、聚合和后续支持的 JOIN 在共享实例执行。Backend 接收结果批次并转换成 PG 行。Quack 线程只访问 DuckDB，PG 目录访问、Heap 读取和 WAL 解码由 PG worker 线程完成。
- Quack 在 loopback 上监听，使用 Prism 内部凭据和服务端只读授权，查询通道仅暴露认可的镜像 SQL。Quack 默认 token 验证之后会放行完整 SQL，生产路径需要验证独立读授权和内部连接隔离。 [Quack 2.0 机制](https://duckdb.org/docs/2.0/quack/overview) · [Quack 鉴权](https://duckdb.org/docs/2.0/quack/security) · [PG 19 后台 worker](https://www.postgresql.org/docs/19/bgworker.html)
- 工作进程不可用、镜像状态变化、延迟超限或 SQL 形态不支持时，使用保持 PG 快照和输出描述的原生计划。执行前校验开关、角色、镜像代和可用性，在首行之前决定执行路径。预备语句和 `SET LOCAL` 回滚都要覆盖计划失效测试。

## 当时拟定的验收条件

- **P0** 在源码编译的 PG 19.0 上验证 worker 内嵌 DuckDB 和 Quack、多个 PG backend 查询、提交后可见及槽推进。当前仅覆盖单整型列和插入批次，读取以实验 SQL 显式调用 Quack。还要验证 C++ 远程 prepare、取消、连接重建和线程信号行为。
- **P1** 实现同一 worker 下单表从配对快照全量初始化、追平 CDC、Quack 查询的完整路径，覆盖 INSERT、UPDATE、DELETE 和回滚。验收包含关闭开关、重建中、镜像缺失、RLS、撤销列权限和强制 generic plan，均检查查询结果、输出类型及 `EXPLAIN`。
- **P2** 分别在 DuckDB 提交前、提交后确认槽前、确认槽后强制停止 worker，验证无缺行、无重复。随后覆盖热备本地重建、延迟超限、slot invalidation 与 promotion。
- **性能** 在有代表性的数据量上分别测 PG 原生、`pg_duckdb` 扫 Heap 和 Prism 列式镜像，并同时记录全量构建吞吐、CDC 延迟、WAL 积压和 OLTP 干扰。当前实验没有采集性能基准。

实验代码与二进制均保留在隔离目录，仓库中的实现从上述边界开始。主库、热备和扩展测试实例均已关闭。
