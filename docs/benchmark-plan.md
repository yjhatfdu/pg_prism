# PostgreSQL 与 Prism 查询性能实验计划

准备阶段已用 TPC-H SF 0.01 验证路由和结果，并完成了 DuckDB 进程内的 AVG 微基准。三个数据集的正式性能实验尚未开始。

## 实验规模

| 工作负载 | 首轮 | 追加档位 | 数据和查询 |
| --- | --- | --- | --- |
| 合成单表 | 100 万行 | 1,000 万、5,000 万行 | 固定数据分布，覆盖全表聚合、筛选、分组、排序和主键范围查询 |
| ClickBench | 1 个 Parquet 分片，约 100 万行 | 5、10 个分片，约 500 万、1,000 万行 | 官方 105 列数据和 43 条 PostgreSQL SQL |
| TPC-H | SF 0.1，`lineitem` 约 60 万行 | SF 1 和 SF 3，`lineitem` 约 600 万、1,800 万行 | 八张原始数据表、22 条查询的覆盖检查，以及用于镜像对比的 JOIN 聚合 |

先用最小档验证结果、路由与清理，再根据每档的用时和磁盘峰值决定是否扩大。每个数据集和规模单独建一套临时集群，同一时间只保留一档。以上行数是计划值或估计，以导入后核对的行数为准。 [TPC-H 规范与 SF 1 基数](https://www.tpc.org/tpc_documents_current_versions/pdf/tpc-h_v3.0.0.pdf)

## 环境与查询对照

本机已确认有源码构建的 PostgreSQL 19.0 和 DuckDB 2.0.1 CLI，机器为 Apple M1 Max、10 核、32 GiB 内存。统一使用包含 `51efe0d` 的 Quack 动态端口修复和宽表支持的构建。正式运行时记录实际二进制版本、构建参数、源码提交和工作区状态。使用项目现有的 PGXS 安装方式和 Quack/httpfs 包。 [安装说明](install.md)

每档使用同一 PG 19.0 实例、同一逻辑库和同一组普通 Heap 表。两组都关闭 `duckdb.force_execution`，分别使用持续连接，采用相同角色、会话设置和查询 SQL。集群使用 UTF-8、`C` 排序规则，查询会话统一时区和日期格式。单次只运行一条查询。PG 采用原生优化器和该构建的默认并行设置，记录运行中实际启用的并行 worker 数。当前 Prism 的 DuckDB worker 配置为 2 个线程。 [查询路由](query-routing.md) · [DuckDB worker 配置](../src/prism_worker.c)

| 模式 | 会话设置 | 确认路径 |
| --- | --- | --- |
| 原生 PG | `prism.enabled = off`、`prism.require_mirror = off` | 原生计划 |
| Prism | `prism.enabled = on`、`prism.require_mirror = on` | JSON 计划的 `Custom Plan Provider` 为 `PrismMirrorScan`，且 `Execution` 为 `Shared DuckDB via pg_duckdb and Quack` |

1. 先完成导入、主键和 `ANALYZE`，再调用 `prism.create_mirror()`，多表在同一个事务内注册。等待全部参与表的 `prism.status.state = 'ready'`，并让 `prism.wait_until_applied()` 确认镜像达到导入提交后的 WAL 位置。计时期间数据保持静止，记录首次镜像构建时间和查询耗时。
2. 计时前，以原生 PG 和严格 Prism 模式跑结果校验及 `EXPLAIN (FORMAT JSON)`。对于无法路由的查询记录 SQLSTATE、原因和原生耗时。查询错误、结果不一致和有效的 Prism 执行分别记录。只有实际走镜像且通过结果校验的查询计算加速比。
3. 比较结果列和行值。完全排序的查询逐行比较，无顺序语义的完整结果按多重集合比较。对存在并列值的 Top-N，校验边界和并列行是否符合 SQL 语义。若原 SQL 含无序 `LIMIT` 或无法判定 Top-N 等价，可用两侧相同的确定性排序另做校验，原查询的性能记录标记为未通过结果判定。
4. 每种模式复用各自的 PG backend，先热身两次，再交替 PG → Prism 和 Prism → PG。单表记录 7 对样本，ClickBench 和 TPC-H 记录 3 对。计时从发送普通 SQL 到客户端收完全部结果，报告每次耗时、中位数和范围。首次镜像查询用独立的新 backend 单独测量。使用自然缓存状态，不主动清空 OS 缓存。
5. `EXPLAIN (ANALYZE, FORMAT JSON)` 只用于解释典型差异，采集 PG 计划与 DuckDB 算子时间。保留普通 SQL 的客户端计时作为比较口径，包含 PostgreSQL 到 DuckDB 的 Quack 路径和结果传输。

## 合成单表

用 `psql` 变量 `rows` 指定上述三个规模之一。按主键顺序生成数据，保持 1,024 个近似均匀的分组和一致的金额生成规则。只建立主键索引。

```sql
CREATE TABLE bench_events (
    id bigint PRIMARY KEY,
    group_id integer NOT NULL,
    amount integer NOT NULL
);

INSERT INTO bench_events
SELECT id, (id % 1024)::integer, ((id * 48271) % 100000)::integer
FROM generate_series(1::bigint, :'rows'::bigint) AS g(id);

ANALYZE bench_events;
```

```sql
-- 计数可能利用 DuckDB 元数据，单列为对照。
SELECT count(*) FROM bench_events;

-- 全表扫描并读取 amount。
SELECT count(*), sum(amount) FROM bench_events;

-- 非索引列筛选，命中约 1%。
SELECT count(*), sum(amount) FROM bench_events WHERE group_id < 10;

-- 分组后取总额最大的 20 组，按分组键打破并列。
SELECT group_id, count(*) AS n, sum(amount) AS total
FROM bench_events
GROUP BY group_id
ORDER BY total DESC, group_id
LIMIT 20;

-- 固定返回 100 行，观察原生主键索引和镜像执行路径。
SELECT id, amount FROM bench_events
WHERE id BETWEEN 500001 AND 500100 ORDER BY id;
```

## ClickBench

固定上游提交 `b243c0a2064f26b0eaba19af089d1d3f7f25f964`。三档依次取 `hits_0`、`hits_{0,20,40,60,80}`、`hits_{0,10,20,30,40,50,60,70,80,90}`，每档包含前一档数据。已用 HTTP HEAD 校验选定对象可访问，三档压缩源文件合计分别约 117 MiB、601 MiB、1,344 MiB。行数待读取 Parquet 元数据与实际导入后核对。 [ClickBench 数据下载](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/README.md)

保留上游 105 列，两种模式读同一张 Heap 表。上游 DDL 中的 `HitColor CHAR` 映射为 `VARCHAR(1)`，先核对源值转换，再导入。其余字段沿用上游 PostgreSQL 类型。尾部加入稳定的 `bigint` 主键，值取 `shard_number * 1000000000::bigint + file_row_number + 1`。导入前核对 Parquet 的逻辑类型、数值范围和日期单位。每次只处理一个分片，使用 DuckDB CLI 流式交给 `psql COPY`。 [PostgreSQL DDL](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/postgresql/create.sql) · [Parquet 行号参数](https://duckdb.org/docs/2.0/data/parquet/overview#parameters)

先检查 43 条查询的实际路由。按 Q0 开始编号，Q23 使用 `SELECT *`，会多返回基准表的主键列。报告原版 43 条中的覆盖数，以及通过结果校验的查询各自的加速比。档位和两处表结构适配随结果注明。 [PostgreSQL 查询](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/postgresql/queries.sql) · [当前表达式路由](query-routing.md)

## TPC-H

从 DuckDB 2.0.1 `tpch` 扩展获取固定版本的 `dbgen` 和查询，DuckDB 源码提交为 `8d78114e90a53823803660bf821f6073ac87da8c`。每档在独立临时目录生成数据，把八张表导入 PG Heap 后注册为同一个 Prism worker 的镜像。主键保留 TPC-H 键关系，包括 `partsupp (ps_partkey, ps_suppkey)` 和 `lineitem (l_orderkey, l_linenumber)`。日期保留 `DATE`，精确小数保留 `NUMERIC(15,2)`，字符串用 `VARCHAR`。保留 22 条查询的参数和语义，记录 PostgreSQL 执行所需的语法调整。 [DuckDB TPC-H 扩展](https://duckdb.org/docs/2.0/core_extensions/tpch)

SF 0.01 功能回归在 `lineitem` 60,175 行、八张原始数据表上执行了 22 条 SQL。22 条均走严格镜像路由，结果逐行与 PG 相同。Q17、Q22 在 DuckDB 端使用 `SUM/COUNT` 和精确除法完成平均值过滤。测试另给 Q17 补了能产生非空结果的记录并在 CDC 应用后对照。正式实验从 SF 0.1 开始，逐档验证执行路径与结果。以下两条简化 JOIN 可用于排查镜像路径的行为。 [TPC-H 小数据回归](../test/tpch.py)

```sql
SELECT o.o_orderpriority, count(*) AS n
FROM orders AS o JOIN lineitem AS l ON o.o_orderkey = l.l_orderkey
GROUP BY o.o_orderpriority ORDER BY o.o_orderpriority;

SELECT n.n_name, count(*) AS n_lines
FROM lineitem AS l
JOIN orders AS o ON l.l_orderkey = o.o_orderkey
JOIN customer AS c ON o.o_custkey = c.c_custkey
JOIN nation AS n ON c.c_nationkey = n.n_nationkey
GROUP BY n.n_name ORDER BY n.n_name;
```

## AVG 微基准

在 Apple M1 Max 上运行 DuckDB 2.0.1，配置 2 个线程。内存表有 200 万行 `DECIMAL(15,2)`，第 `i` 行的值为 `((i * 48271) % 40001 - 20000) * 0.01`。分组键分别为 `i % 1024` 和 `i % 100000`，过滤阈值为 `0.12345`。三种实现的命中组集合相同。每种查询先执行两次预热，再以交替次序执行同一份预编译查询 12 次，计时包含 DuckDB 执行和读取结果。

| 工作负载 | 原生 `AVG` 转 `DECIMAL` | 原 `SUM/COUNT` 加精确除法 | `prism_pg_avg` |
| --- | ---: | ---: | ---: |
| 全表聚合 | 0.830 ms | 0.798 ms | 1.285 ms |
| 1,024 组 `HAVING` | 4.988 ms | 4.382 ms | 4.112 ms |
| 100,000 组 `HAVING` | 14.270 ms | 21.580 ms | 16.311 ms |

表中为中位数。对照实验为 `SUM/COUNT` 换用分块除法，10 万组时分别得到 `SUM/COUNT` 16.500 ms、`prism_pg_avg` 17.034 ms。当前镜像路由统一使用 `SUM/COUNT` 加精确除法。

## 磁盘预算与逐档清理

准备阶段 `df -h` 显示项目目录和 `/tmp` 属于同一 APFS 数据卷，可用空间约 144 GiB。先按 **单档 32 GiB、卷可用空间下限 64 GiB** 控制运行。预算覆盖 PGDATA、Heap 与索引、PG WAL、DuckDB 文件与 WAL、导入源及临时文件。每档在下载、导入、镜像初始化和计时各阶段监控空间，达到阈值就停止该档并清理。使用小档实测峰值估算能否继续扩大。

1. 为每档创建独立的临时目录。把 PGDATA、PG socket、默认的 `<PGDATA>.pg_prism`、导入源、DuckDB 临时文件和服务日志全部放在该目录下。共用已安装的二进制和扩展。TPC-H 生成器如需安装 `tpch`，用该档的 `extension_directory`。
2. 用 `du` 和运行期间的采样记录临时目录峰值，用 `pg_total_relation_size()` 记录 Heap 与索引，用 `prism.disk_usage` 和 `prism.table_disk_usage` 记录 DuckDB 文件占用和表级估算。在该档目录外保留结果、查询计划、版本、数据来源、实际行数与错误摘要。
3. 关闭该档客户端，用该集群的 `pg_ctl -D <PGDATA> -m fast -w stop` 停库，确认该目录对应的 postmaster 和 worker 已退出，然后删除临时目录。正常完成、失败、中止或超过磁盘预算都走同一清理路径。
4. 确认临时路径已清除，记录清理前后的 `df`。目录采样和 APFS 卷的可用空间变化各自记录。完成清理校验后才启动下一档。
