# pg_prism

[English](README.md)

**pg_prism 为已有的 PostgreSQL Heap 表提供 DuckDB 列式分析。** 符合条件的报表沿用原 PostgreSQL 连接、表名和 SQL，业务事务直接读写原 Heap 表。

每个登记了镜像的数据库由一个后台 worker 构建一致性 Heap 快照，并通过持久逻辑槽批量同步变更。同库镜像共用一个 DuckDB 实例和一个 loopback Quack 服务。物理备库重放镜像登记后，在本节点构建镜像。

## 安装

CI 使用 **PostgreSQL 18.7 和 19.0**、**DuckDB 2.0.1** 和应用 Prism 适配补丁的 **pg_duckdb 1.2.2** 构建并验收 pg_prism。安装包面向 Darwin arm64、Linux amd64 和 Linux arm64。两个 PG 模块共用一份私有 DuckDB 动态库，包中包含签名的 Quack 和 httpfs。PostgreSQL 18 需要先设置 `wal_level = logical` 再登记镜像。[安装](docs/install.zh.md#构建与安装) · [CI 包](docs/install.zh.md#构建与安装-ci-包)

## 快速开始

[快速开始](docs/quickstart.zh.md)展示如何登记已有表、验证报表是否走镜像，以及应用如何处理异步同步。在已经预加载两个模块的实例上，可在已有 `orders` 源表的数据库执行以下 SQL。

```sql
CREATE EXTENSION pg_prism CASCADE;
SELECT prism.create_mirror('orders');
SELECT source, state, reason FROM prism.status;
```

等镜像进入 `ready` 后，在报表连接启用路由。

```sql
SET prism.enabled = on;
EXPLAIN (ANALYZE, COSTS OFF) SELECT sum(amount) FROM orders;
```

走镜像的计划显示 `PrismMirrorScan` 和 `Execution: Shared DuckDB via pg_duckdb and Quack`。报表必须走镜像时，使用 `prism.require_mirror = on`。在 PostgreSQL 与镜像间按代价自动选路是试验性功能，默认 `off`，可在报表会话中执行 `SET prism.cost_based_routing = on` 开启。[查询路由](docs/query-routing.md)

## 功能对比

| 能力 | **pg_prism** | pg_duckdb<br>扫描 Heap | pg_duckdb<br>读取 Parquet | pg_ducklake | pg_mooncake | Citus Columnar | ClickHouse<br>+ ClickPipes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 保留原 Heap 表供业务读写 | **✓** | ✓ | ✓ | ✓ | ✓ | ✗ | ✓ |
| 报表沿用原 PostgreSQL 表名和 SQL | **✓** | ✓ | ✗ | ✗ | ✗ | ✓ | ✗ |
| 自动将 Heap 变更同步到列式副本 | **✓** | ✗ | 需额外配置 | 需额外配置 | ✓ | ✗ | ✓ |
| 无需单独部署分析数据库 | **✓** | ✓ | ✓ | ✓ | ✓ | ✓ | ✗ |

✓ 表示该方案支持，✗ 表示该用法缺少该能力。「需额外配置」表示要另接组件或数据管道。

Prism 的 SQL 路由适用于符合条件的只读查询。pg_duckdb 扫描 Heap 时直接读取源表。Parquet 要另建导出管道以跟进源表变更，pg_ducklake 可通过 pg_duckpipe 同步。Citus 转换表存储后可沿用报表 SQL，转换后的列式表采用追加写入。[pg_duckdb 扫描 Heap](https://github.com/duckdb/pg_duckdb#querying-your-existing-postgresql-data) · [pg_duckdb 读 Parquet](https://github.com/duckdb/pg_duckdb#querying-external-data-your-first-data-lake-query) · [pg_ducklake](https://github.com/relytcloud/pg_ducklake#key-features) · [pg_duckpipe](https://github.com/relytcloud/pg_duckpipe) · [pg_mooncake](https://github.com/Mooncake-Labs/pg_mooncake#quick-start) · [Citus Columnar](https://docs.citusdata.com/en/v13.0/admin_guide/table_management.html#columnar-storage) · [ClickPipes](https://clickhouse.com/docs/integrations/clickpipes/postgres)

- **按库启用。** 安装并预加载后，通过 SQL 登记表并在报表会话开启路由，PostgreSQL 自动启动 worker 和本地 DuckDB 实例。[快速开始](docs/quickstart.zh.md)
- **提交后异步同步。** PostgreSQL 提交无需等待 DuckDB。启用逻辑解码可能增加 WAL 量，后台同步会占用 CPU 和 I/O。单写入端、空闲轮询间隔 10 ms 的抽测中，单行变更从提交到镜像可见的中位延迟为 **8–9 ms**。报表需要看到指定提交时，可等待对应的 WAL 位置。[CDC 延迟实测](docs/benchmark-plan.md#cdc-延迟抽测) · [提交后读取](docs/query-routing.md#提交后读取)
- **直接在 DuckDB 列式存储上做扫描和聚合。** 5,000 万行 ClickBench 中，同样 26 条结果通过校验的查询，中位耗时合计为 Prism **3.45 秒**、DuckDB 直读 Parquet **5.96 秒**、PostgreSQL Heap **371.98 秒**。其中 Prism 使用本地 DuckDB 镜像文件。[ClickBench 实测](docs/benchmarks/clickbench.zh.md#查询性能)

## 支持范围

- UTF-8 数据库中的持久化独立 Heap 表，源列类型和主键满足映射条件。支持整数、UUID 和字符串的单列及复合主键。
- 异步复制已提交的插入、更新、删除和清空操作，支持持久 WAL 进度和单表结构同步。
- 支持符合条件的过滤、JOIN、聚合、CTE、窗口函数和绑定参数，继续使用原有 PostgreSQL 表列权限。
- 按库在线启用、物理备库本地构建、镜像状态与磁盘用量、单表重建和可配置的 WAL 保留上限。

## 状态与限制

通过 `prism.status` 查看单表就绪状态，通过 `prism.node_status` 查看 worker 和 WAL 保留量。Prism 槽默认上限为 10 GB，超过上限时 worker 暂停镜像同步并释放槽。[监控与恢复](docs/operations.md)

写入、事务敏感的读和依赖行级安全策略的查询由 PostgreSQL 执行。应用按会话开启镜像路由，镜像读取异步应用的数据。[应用接入](docs/query-routing.md) · [镜像运维](docs/operations.md)

## 文档

| 主题 | 中文 | English |
| --- | --- | --- |
| 创建首张镜像并运行报表查询 | [快速开始](docs/quickstart.zh.md) | [Quick start](docs/quickstart.md) |
| 构建与安装 | [安装](docs/install.zh.md) | [Install](docs/install.md) |
| 会话设置、提交后读取与执行计划 | [查询路由](docs/query-routing.md) | [Query routing](docs/query-routing.en.md) |
| 监控、恢复与备库 | [镜像运维](docs/operations.md) | [Operations](docs/operations.en.md) |
| 实验范围、复现命令与结果 | [基准实验](docs/benchmark-plan.md) | [Benchmark plan](docs/benchmark-plan.en.md) |
| 单表至 1 亿行 | [基准报告](docs/benchmarks/single-table.zh.md) | [Benchmark report](docs/benchmarks/single-table.en.md) |
| ClickBench 1,000 万与 5,000 万行 | [基准报告](docs/benchmarks/clickbench.zh.md) | [Benchmark report](docs/benchmarks/clickbench.en.md) |
| TPC-H 至 SF 3 | [实测结果](docs/benchmark-plan.md#sf-0113-实测) | [Benchmark results](docs/benchmark-plan.en.md#sf-01-1-and-3-results) |
| ClickBench 与 TPC-H 试验性自动选路 | [逐条计时](docs/benchmarks/auto-routing.zh.md) | [Per-query timings](docs/benchmarks/auto-routing.en.md) |
| 快照初始化性能 | [Scanner 实验](docs/initialization-postgres-experiment.md) | [Scanner experiment](docs/initialization-postgres-experiment.en.md) |
| 上游集成实验 | [集成实验](docs/mirror-upstream-notes.md) | [Research notes](docs/mirror-upstream-notes.en.md) |

## 项目

pg_prism 原创代码采用 PostgreSQL License。[许可证](LICENSE) · [第三方许可声明](THIRD_PARTY_NOTICES.md) · [变更记录](CHANGELOG.md) · [安全政策](SECURITY.md)
