# PostgreSQL 与 Prism 查询性能实验计划

[English](benchmark-plan.en.md)

依次执行合成单表、ClickBench 和 TPC-H。已完成窄表三个行数档、35 列宽表两个行数档，ClickBench 的 100 万、1,000 万和 5,000 万行实验，以及 TPC-H 的 SF 0.1、1、3 三档。合成单表的 100 万行窄表保留 2 和 10 线程的对照。准备阶段还用 TPC-H SF 0.01 验证过路由和结果，并完成了 DuckDB 进程内的 AVG 微基准。

## 实验规模

| 工作负载 | 首轮 | 追加档位 | 数据和查询 |
| --- | --- | --- | --- |
| 合成单表 | 100 万行 | 1,000 万、1 亿行，另有 100 万和 1,000 万行宽表 | 三列窄表用于比较行数，35 列事实表用于比较列宽与读取列数 |
| ClickBench | 1 个 Parquet 分片，约 100 万行 | 5、10、50、100 个分片，最高为官方全量 99,997,497 行 | 官方 105 列数据和 43 条 PostgreSQL SQL |
| TPC-H | SF 0.1，`lineitem` 约 60 万行 | SF 1 和 SF 3，`lineitem` 约 600 万、1,800 万行 | 八张原始数据表、22 条查询的覆盖检查，以及用于镜像对比的 JOIN 聚合 |

先用最小档验证结果、路由与清理，再根据每档的用时和磁盘峰值决定是否扩大。每个数据集和规模单独建一套临时集群，同一时间只保留一档。以上行数是计划值或估计，以导入后核对的行数为准。 [TPC-H 规范与 SF 1 基数](https://www.tpc.org/tpc_documents_current_versions/pdf/tpc-h_v3.0.0.pdf)

## 环境与查询对照

实验使用 Apple M1 Max（10 核、32 GiB 内存）、源码构建的 PostgreSQL 19.0 和 DuckDB 2.0.1。复测时通过 PGXS 安装，并使用配套的 Quack 和 httpfs 扩展。记录每次运行使用的二进制版本、构建参数和源码提交。 [安装说明](install.zh.md)

每档使用同一 PG 19.0 实例、同一逻辑库和同一组普通 Heap 表。两组都关闭 `duckdb.force_execution`，分别使用持续连接，采用相同角色、会话设置和查询 SQL。集群使用 UTF-8、`C` 排序规则，查询会话统一时区和日期格式。单次只运行一条查询。PG 采用原生优化器和该构建的默认并行设置，记录运行中实际启用的并行 worker 数。Prism 的 `prism.duckdb_threads` 默认由 DuckDB 自动选择。单表脚本可用 `--duckdb-threads` 指定线程数，报告保存 worker 实际使用的配置值。复测首档可指定 `--duckdb-threads 2` 保持原线程预算。 [查询路由](query-routing.md) · [DuckDB 线程配置](operations.md#duckdb-线程数)

| 模式 | 会话设置 | 确认路径 |
| --- | --- | --- |
| 原生 PG | `prism.enabled = off`、`prism.require_mirror = off` | 原生计划 |
| Prism | `prism.enabled = on`、`prism.require_mirror = on` | JSON 计划的 `Custom Plan Provider` 为 `PrismMirrorScan`，且 `Execution` 为 `Shared DuckDB via pg_duckdb and Quack` |

1. 先完成导入、主键和 `ANALYZE`，再调用 `prism.create_mirror()`，多表在同一个事务内注册。等待全部参与表的 `prism.status.state = 'ready'`，并让 `prism.wait_until_applied()` 确认镜像达到导入提交后的 WAL 位置。计时期间数据保持静止，记录首次镜像构建时间和查询耗时。
2. 计时前，以原生 PG 和严格 Prism 模式跑结果校验及 `EXPLAIN (FORMAT JSON)`。对于无法路由的查询记录 SQLSTATE、原因和原生耗时。查询错误、结果不一致和有效的 Prism 执行分别记录。只有实际走镜像且通过结果校验的查询计算加速比。
3. 比较结果列和行值。完全排序的查询逐行比较，无顺序语义的完整结果按多重集合比较。对存在并列值的 Top-N，校验边界和并列行是否符合 SQL 语义。若原 SQL 含无序 `LIMIT` 或无法判定 Top-N 等价，可用两侧相同的确定性排序另做校验，原查询的性能记录标记为未通过结果判定。
4. 每种模式复用各自的 PG backend，先热身两次，再交替 PG → Prism 和 Prism → PG。单表记录 7 对样本，ClickBench 和 TPC-H 记录 3 对。计时从发送普通 SQL 到客户端收完全部结果，报告每次耗时、中位数和范围。首次镜像查询用独立的新 backend 单独测量。使用自然缓存状态，不主动清空 OS 缓存。
5. `EXPLAIN (ANALYZE, FORMAT JSON)` 只用于解释典型差异，采集 PG 计划与 DuckDB 算子时间。保留普通 SQL 的客户端计时作为比较口径，包含 PostgreSQL 到 DuckDB 的 Quack 路径和结果传输。

在仓库根目录运行以下示例。将 `DUCKDB` 设为 DuckDB 2.0.1 CLI 的路径。执行 Parquet 并发测试时，还需将 `DUCKDB_LIBRARY` 设为配套动态库的路径。

## 合成单表

使用 [单表运行脚本](../bench/single_table.py)执行一个档位。它依赖 Python 3.11+ 和已按 [安装说明](install.zh.md)构建的 PostgreSQL 19 与两套扩展。默认只核对路由和结果。每次调用创建自己的临时集群，结束时停库并删除数据，JSON 报告保留在指定目录。

```sh
export PG_BIN=/path/to/pg19/bin

python3 bench/single_table.py --pg-bin "$PG_BIN" --rows 10000 \
  --report results/bench-preparation/single-table-verify.json
```

正式计时显式加 `--measure`，首档用 `--rows 1000000`。先核对五条查询的镜像路由和结果，再使用两条持续连接做两次预热和七对交替采样。报告保留原始样本、中位数、范围、独立后端的首次镜像查询耗时，以及全表扫描和分组查询的实际计划。客户端耗时从发送 SQL 到 `psql` 读完结果并返回结束标记，包含本地客户端与 PG 的通信。首次镜像查询复用同一个已运行的 worker 和自然缓存状态。可用 `--build-manifest` 记录二进制来源，报告也保存实际模块的 SHA-256。

默认每两秒采样档位目录的已分配块和所在卷的可用空间，同时在加载、镜像就绪、查询校验和停库前后记录用量。触及预算便停止这个档位。只在报告确认临时目录已清理后启动下一档。

窄表各档使用同样的生成公式，按主键顺序生成数据，保持 1,024 个近似均匀的分组和一致的金额分布。只建立主键索引。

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

### 35 列事实表

用 `--wide --rows 1000000` 保持行数以及原三列的值，额外生成日期、时间戳、字符串维度、布尔标志、两列固定精度金额和 16 列整数度量。按同样的方式运行原五条查询，比较表变宽后 PG 与 Prism 的少列读取表现。另测 18 列度量全表聚合、按日期及字符串维度分组取 Top 20，以及用主键范围返回 100 行全部 35 列。宽表与窄表分别建临时集群，报告记录实际 DDL、生成 SQL 和磁盘用量。 [数据与查询定义](../bench/single_table.py) · [单表数据与图表](benchmarks/single-table.zh.md)

## ClickBench

固定上游提交 `b243c0a2064f26b0eaba19af089d1d3f7f25f964`。各档取 `hits_0`、`hits_{0,20,40,60,80}`、`hits_{0,10,20,30,40,50,60,70,80,90}`、`hits_{0,2,4,…,98}` 或全部 `hits_{0..99}`，每档包含前一档数据。10 分片、50 分片和全量的压缩源文件合计分别约 1.31 GiB、6.74 GiB 和 13.73 GiB。行数以 Parquet 和实际导入核对结果为准。 [ClickBench 数据下载](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/README.md)

保留上游 105 列，两种模式读同一张 Heap 表。上游 DDL 中的 `HitColor CHAR` 映射为 `VARCHAR(1)`，先核对源值转换，再导入。其余字段沿用上游 PostgreSQL 类型。尾部加入稳定的 `bigint` 主键，值取 `shard_number * 1000000000::bigint + file_row_number + 1`。导入前核对 Parquet 的逻辑类型、数值范围和日期单位。每次只处理一个分片，使用 DuckDB CLI 流式交给 `psql COPY`。 [PostgreSQL DDL](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/postgresql/create.sql) · [Parquet 行号参数](https://duckdb.org/docs/2.0/data/parquet/overview#parameters)

先检查 43 条查询的实际路由。按 Q0 开始编号，Q23 使用 `SELECT *`，会多返回基准表的主键列。报告原版 43 条中的覆盖数，以及通过结果校验的查询各自的加速比。档位和两处表结构适配随结果注明。 [PostgreSQL 查询](https://github.com/ClickHouse/ClickBench/blob/b243c0a2064f26b0eaba19af089d1d3f7f25f964/postgresql/queries.sql) · [当前表达式路由](query-routing.md)

[ClickBench 运行脚本](../bench/clickbench.py)支持 `--shards 1|5|10|50|100`。脚本校验每个 Parquet 分片的类型和 UTF-8，按 Unix epoch 将日期的天数和时间戳的秒数恢复为 PG 类型，再将 CSV 流直接交给 PG `COPY`。每个分片成功导入后删除临时副本。原版无序 `LIMIT` 和出现不同排序结果的查询保留原生 PG 耗时，可另核对补充了确定性排序的版本。

```sh
python3 bench/clickbench.py --pg-bin "$PG_BIN" --duckdb "$DUCKDB" --measure \
  --report results/benchmark/clickbench-hits-0.json

python3 bench/clickbench.py --pg-bin "$PG_BIN" --duckdb "$DUCKDB" --shards 10 --measure \
  --report results/benchmark/clickbench-10000000-threads10.json
```

5000 万行档使用 `--shards 50 --max-gib 62`。临时集群的预算包含 Heap、索引、WAL、镜像和查询溢写。如果两种执行方式共用已下载的分片，可用 `--source-dir` 传入暂存目录。该目录也需要计入卷占用，在两组实验结束后清理。

在首档的 43 条原版查询中，39 条走镜像，其中 27 条的结果直接校验通过。4 条回退到原生 PG。11 条有排序条件的查询返回不同的行或顺序，另有 1 条使用无序 `LIMIT`。27 条参与对照的查询耗时比中位数为 15.0 倍。这是后续表达式路由改进前的结果。

### DuckDB 直接读取 Parquet

可在同一主机上单独执行 [Parquet 对照脚本](../bench/clickbench_parquet.py)。它通过 `read_parquet` 视图提供同一套列名、时间类型、UTF-8 文本和辅助主键，并以同一份 43 条 SQL 执行两次预热和三次计时。输入保持为 Parquet。报告记录分片 SHA-256、结果 SHA-256、实际线程数和发生的查询错误。DuckDB 原生 AVG 的输出精度以及未指定完整排序的结果仍需分别核对。

```sh
python3 bench/clickbench_parquet.py --duckdb "$DUCKDB" --shards 10 --threads 10 \
  --report results/benchmark/clickbench-parquet-10000000-threads10.json
```

全量对照使用 `--shards 100`。查询期间需要保留全部输入分片，脚本将 DuckDB 溢写限制在临时目录内。结束后清理输入和溢写，保留 JSON 报告。

### 1000 万行共享实例并发

[并发检查脚本](../bench/clickbench_concurrency.py)在两条路径上分别压测同一套 1000 万行分片。Prism 使用独立 PG 连接并开启严格镜像模式。Parquet 路径由 DuckDB C API 在一个数据库实例中创建多个连接。两组各使用 10 个 DuckDB 线程，默认测试 1、4、8、16 个并发客户端，每档连续发出查询 30 秒后等待在途请求完成。

客户端轮流执行去重、分组、正则、字符串过滤、宽聚合和时间窗口过滤等七条查询。Top-N 使用确定性排序。每条并发结果与该路径的串行基准进行哈希核对，报告记录完成数、错误、结果不一致、吞吐和 P95/P99 延迟。Prism 还核对测试前后的镜像状态及 worker PID。

```sh
python3 bench/clickbench_concurrency.py prism --pg-bin "$PG_BIN" --duckdb "$DUCKDB" \
  --report results/benchmark/clickbench-prism-concurrency-10000000-threads10.json

python3 bench/clickbench_concurrency.py parquet --duckdb "$DUCKDB" \
  --duckdb-library "$DUCKDB_LIBRARY" \
  --report results/benchmark/clickbench-parquet-concurrency-10000000-threads10.json
```

### 1000 万与 5000 万行实测

报告包含全部查询的逐项计时、导入与存储成本，以及 1,000 万行并发测试。 [中文版](benchmarks/clickbench.zh.md) · [English report](benchmarks/clickbench.en.md)

PG 19.0 与 DuckDB 2.0.1 在两个档位都完成了 43 条原 SQL 的路由校验。1000 万行档有 33 条 PG 与 Prism 的结果原样一致，5000 万行档有 34 条。其余查询补齐排序键后结果一致。两档中三种路径都通过原始结果逐行校验的同一组 26 条 SQL，按查询中位耗时求和如下。

| 行数 | 原生 PG | Prism | DuckDB 直读 Parquet |
| --- | ---: | ---: | ---: |
| 10,000,000 | 48.02 s | 0.860 s | 1.684 s |
| 50,000,000 | 371.98 s | 3.452 s | 5.962 s |

5000 万行的 COPY 耗时 770.75 秒，镜像注册到就绪耗时 300.96 秒。临时集群采样峰值为 51.89 GiB，公用分片另占 6.74 GiB。

## TPC-H

从 DuckDB 2.0.1 `tpch` 扩展获取固定版本的 `dbgen` 和查询，DuckDB 源码提交为 `8d78114e90a53823803660bf821f6073ac87da8c`。每档在独立临时目录生成数据，把八张表导入 PG Heap 后注册为同一个 Prism worker 的镜像。主键保留 TPC-H 键关系，包括 `partsupp (ps_partkey, ps_suppkey)` 和 `lineitem (l_orderkey, l_linenumber)`。日期保留 `DATE`，精确小数保留 `NUMERIC(15,2)`，字符串用 `VARCHAR`。使用 22 条固定参数的上游 SQL。 [DuckDB TPC-H 扩展](https://duckdb.org/docs/2.0/core_extensions/tpch)

将 `PG_DUCKDB_SOURCE` 设为构建适配器时使用的 pg_duckdb 源码目录，保留 DuckDB 子模块。将 `TPCH_EXTENSION` 设为配套的 `tpch.duckdb_extension` 文件路径。

[TPC-H 运行脚本](../bench/tpch.py)默认使用 pg_duckdb 的基准 schema，包含主键、外键和二级索引。`--pk-only` 可使用仅有主键的 schema。脚本逐表 COPY，随即删除 CSV，记录八张表的快照行数、索引占用、镜像就绪时间和临时目录峰值。测试通过严格镜像模式验证 22 条查询，再用两次预热和三对样本记录端到端耗时。PG 基线和 Prism 轮流在同一集群执行。 [上游基准 schema](https://github.com/duckdb/pg_duckdb/blob/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d/scripts/tpch/schemas/create-schema.sql)

```sh
python3 bench/tpch.py --pg-bin "$PG_BIN" --duckdb "$DUCKDB" \
  --upstream "$PG_DUCKDB_SOURCE" --tpch-extension "$TPCH_EXTENSION" \
  --scale-factor 0.1 --measure --report results/benchmark/tpch-sf0.1-threads10.json
```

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

### SF 0.1、1、3 实测

源码构建的 PostgreSQL 19.0 与配置了 10 个 DuckDB 线程的 Prism 完成三档对照。每档 22 条原 SQL 均执行镜像查询，结果与原生 PG 一致。下表加总每条查询三次采样的中位耗时。

| SF | `lineitem` 行数 | 原生 PG | Prism | PG / Prism | 临时目录峰值 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 0.1 | 600,572 | 0.635 秒 | 0.225 秒 | 2.82 倍 | 0.92 GiB |
| 1 | 6,001,215 | 9.815 秒 | 0.475 秒 | 20.67 倍 | 3.63 GiB |
| 3 | 17,996,609 | 27.382 秒 | 0.880 秒 | 31.11 倍 | 8.82 GiB |

SF 3 的 PG 表和索引为 5.47 GiB，DuckDB 镜像为 1.58 GiB。逐表 COPY 合计 1,125.06 秒，镜像注册到就绪为 42.55 秒。Q17 得到非空的精确数值结果，Q22 得到 7 行，两条查询都与 PG 一致。Q11 在 SF 3 的固定参数下两端均返回 0 行。

## 试验性自动选路

ClickBench 和 TPC-H 脚本都接受 `--auto-route`，在同一数据和集群上轮换执行原生 PG、强制镜像和自动模式。脚本只在自动选路的测试会话中启用 `prism.cost_based_routing`，实例默认仍为 `off`。报告记录各条 SQL 的实际选路、三侧样本、结果校验和显著误选。此模式自带计时。[逐条结果与校准](benchmarks/auto-routing.zh.md)

## AVG 微基准

在 Apple M1 Max 上运行 DuckDB 2.0.1，配置 2 个线程。内存表有 200 万行 `DECIMAL(15,2)`，第 `i` 行的值为 `((i * 48271) % 40001 - 20000) * 0.01`。分组键分别为 `i % 1024` 和 `i % 100000`，过滤阈值为 `0.12345`。三种实现的命中组集合相同。每种查询先执行两次预热，再以交替次序执行同一份预编译查询 12 次，计时包含 DuckDB 执行和读取结果。

| 工作负载 | 原生 `AVG` 转 `DECIMAL` | 原 `SUM/COUNT` 加精确除法 | `prism_pg_avg` |
| --- | ---: | ---: | ---: |
| 全表聚合 | 0.830 ms | 0.798 ms | 1.285 ms |
| 1,024 组 `HAVING` | 4.988 ms | 4.382 ms | 4.112 ms |
| 100,000 组 `HAVING` | 14.270 ms | 21.580 ms | 16.311 ms |

表中为中位数。对照实验为 `SUM/COUNT` 换用分块除法，10 万组时分别得到 `SUM/COUNT` 16.500 ms、`prism_pg_avg` 17.034 ms。当前镜像路由统一使用 `SUM/COUNT` 加精确除法。[AVG 执行语义](query-routing.md#pg_duckdb-衔接)

## CDC 延迟抽测

开发阶段在 macOS arm64 上对单张镜像做了延迟抽测。PG 19.0 和 DuckDB 2.0.1 同机运行，镜像初始 10 万行，两列 `BIGINT`，单写入端依次提交，无并发分析查询。每格取 12 次样本的中位数，计时从 PG 提交返回到 `prism.status.applied_lsn` 覆盖该次写入。测量使用默认的 WAL 末尾立即提交，以及 `flush_ms = 20` 和 `batch_rows = 10000`。

| PG 每事务变更行数 | 空闲 WAL 轮询间隔 | INSERT | UPDATE | DELETE |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 100 ms | 73 ms | 41 ms | 66 ms |
| 1 | 10 ms | 9 ms | 8 ms | 9 ms |
| 10000 | 10 ms | 18 ms | 30 ms | 15 ms |

## 磁盘预算与逐档清理

单表、ClickBench 和 TPC-H 脚本通过 `--max-gib` 设置单档占用预算（默认 32 GiB），通过 `--min-free-gib` 设置卷可用空间下限（默认 64 GiB）。预算应包含 PGDATA、Heap 与索引、PG WAL、DuckDB 文件与 WAL、导入源和临时文件。根据小档实测峰值判断能否扩大规模。

1. 为每档创建独立的临时目录。把 PGDATA、PG socket、默认的 `<PGDATA>.pg_prism`、导入源、DuckDB 临时文件和服务日志全部放在该目录下。共用已安装的二进制和扩展。TPC-H 生成器如需安装 `tpch`，用该档的 `extension_directory`。
2. 用 `du` 和运行期间的采样记录临时目录峰值，用 `pg_total_relation_size()` 记录 Heap 与索引，用 `prism.disk_usage` 和 `prism.table_disk_usage` 记录 DuckDB 文件占用和表级估算。在该档目录外保留结果、查询计划、版本、数据来源、实际行数与错误摘要。
3. 关闭该档客户端，用该集群的 `pg_ctl -D <PGDATA> -m fast -w stop` 停库，确认该目录对应的 postmaster 和 worker 已退出，然后删除临时目录。正常完成、失败、中止或超过磁盘预算都走同一清理路径。
4. 确认临时目录已清除后再启动下一档。
