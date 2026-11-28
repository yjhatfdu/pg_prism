# pg_prism

[English](README.md)

pg_prism 为 PostgreSQL Heap 表维护本地 DuckDB 镜像。PostgreSQL 处理事务并保留权威数据，应用可以通过原有 PostgreSQL 连接，把符合条件的分析型 `SELECT` 路由到镜像。

每个登记了镜像的数据库由一个后台 worker 构建一致性 Heap 快照，并通过持久逻辑槽批量同步变更。同库镜像共用一个 DuckDB 实例和一个 loopback Quack 服务。物理备库重放镜像登记后，在本节点构建镜像。

## 安装

预览版安装包面向 **PostgreSQL 18.7 和 19.0**、**DuckDB 2.0.1** 和应用 Prism 适配补丁的 **pg_duckdb 1.2.2**。两个模块共用一份私有 DuckDB 动态库，包中同时包含签名的 Quack 和 httpfs。CI 为 Darwin arm64、Linux amd64 和 Linux arm64 构建包。PostgreSQL 18 需要先设置 `wal_level = logical` 再登记镜像。[安装与平台验证](docs/install.zh.md#平台与-duckdb-发布文件) · [CI 包](docs/install.zh.md#构建与安装-ci-包)

## 快速开始

[完整快速开始](docs/quickstart.zh.md)演示如何从独立集群开始建镜像、查看 DuckDB 执行计划，以及用一笔更新验证 CDC。在已经预加载两个模块的实例上，可在已有 `orders` 源表的数据库执行以下 SQL。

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
| 创建首张镜像并验证 CDC | [快速开始](docs/quickstart.zh.md) | [Quick start](docs/quickstart.md) |
| 构建、安装及升级 | [安装](docs/install.zh.md) | [Install](docs/install.md) |
| 会话设置、提交后读取与执行计划 | [查询路由](docs/query-routing.md) | [Query routing](docs/query-routing.en.md) |
| 监控、恢复与备库 | [镜像运维](docs/operations.md) | [Operations](docs/operations.en.md) |
| 实验范围、复现命令与结果 | [基准实验](docs/benchmark-plan.md) | [Benchmark plan](docs/benchmark-plan.en.md) |
| 单表至 1 亿行 | [基准报告](docs/benchmarks/single-table.zh.md) | [Benchmark report](docs/benchmarks/single-table.en.md) |
| ClickBench 1,000 万与 5,000 万行 | [基准报告](docs/benchmarks/clickbench.zh.md) | [Benchmark report](docs/benchmarks/clickbench.en.md) |
| TPC-H 至 SF 3 | [实测结果](docs/benchmark-plan.md#sf-0113-实测) | [Benchmark results](docs/benchmark-plan.en.md#sf-01-1-and-3-results) |
| ClickBench 与 TPC-H 试验性自动选路 | [逐条计时](docs/benchmarks/auto-routing.zh.md) | [Per-query timings](docs/benchmarks/auto-routing.en.md) |
| 快照初始化性能 | [Scanner 实验](docs/initialization-postgres-experiment.md) | [Scanner experiment](docs/initialization-postgres-experiment.en.md) |
| 架构与早期实验 | [预研记录](docs/mirror-upstream-notes.md) | [Research notes](docs/mirror-upstream-notes.en.md) |

## 项目

pg_prism 原创代码采用 PostgreSQL License。[许可证](LICENSE) · [第三方许可声明](THIRD_PARTY_NOTICES.md) · [变更记录](CHANGELOG.md) · [安全政策](SECURITY.md)
