# 应用接入与查询路由

[English](query-routing.en.md) · [快速开始](quickstart.zh.md)

应用通过 PostgreSQL 协议连接已启用镜像的数据库，使用普通 SQL、驱动参数和原有的表权限。Prism 根据连接所在的数据库选择对应 worker 的 DuckDB 和 Quack 服务，应用沿用 PostgreSQL 的连接地址和端口。[SQL 启用与报表角色](install.zh.md#通过-sql-按库启用)

## 选择读取方式

| 连接设置 | 适用场景 | 查询行为 |
| --- | --- | --- |
| `prism.enabled` 和 `prism.require_mirror` 均为 `off`，默认 | 业务查询和事务 | 由常规 PG 路径执行。 |
| `SET prism.enabled = on` | 可接受异步数据和 PG 回退的分析 | 符合条件的查询走镜像。镜像过旧、不可用或 SQL 超出支持范围时走常规 PG 路径。 |
| 再设 `SET prism.cost_based_routing = on` | 试验混合点查和分析的报表连接 | PostgreSQL 比较原生路径和镜像路径的估算代价。此选项默认 `off`。 |
| `SET prism.require_mirror = on` | 必须限制在镜像上执行的重报表 | 单独打开即可启用路由。顶层 `SELECT` 读取用户表而无法走镜像时，返回 SQLSTATE `55000`。 |

路由入口是自动提交下的独立只读 `SELECT`。事务块、带锁查询和使用事务级快照的语句保留 PostgreSQL 事务语义。启用 `prism.require_mirror` 时，这些场景里的用户表读取会被拒绝。无表表达式、系统目录和 `prism` 的管理查询可以继续使用，写入使用 PostgreSQL。

把报表连接与事务连接分开。会话设置、`PREPARE` 和最低 WAL 水位都跟物理连接相关。可以在报表连接初始化时设置模式，也可以为实际登录的报表角色设置数据库级默认值，例如 `ALTER ROLE report_user IN DATABASE postgres SET prism.enabled = on;`。交还连接前清理请求写入的 `prism.min_lsn`，并恢复连接应有的路由设置。事务块内的 `SET LOCAL` 仍遵循事务读取规则。

### 按代价选择执行路径（试验性）

```sql
SET prism.enabled = on;
SET prism.cost_based_routing = on;
EXPLAIN SELECT sum(amount) FROM orders;
```

自动选路需要 `prism.enabled = on`。`prism.require_mirror = on` 优先于代价比较。运行 `RESET prism.cost_based_routing` 可恢复会话继承的设置，也可显式设为 `off` 以恢复优先镜像。代价模型按基准测试校准，实际选路可能随数据规模、分布和硬件变化。

对基础表和已展开到同一层的关系，Prism 在 PostgreSQL 选择最终路径时加入镜像候选。对派生聚合、CTE 和带子计划的查询，Prism 先取得完整的原生计划，再比较整条 SQL 的镜像估算与原生代价。镜像胜出时复用严格镜像模式的 SQL 转换、结果处理和原生回退计划。顶层窗口和集合运算在自动模式下仍由 PG 执行。

镜像成本按投影、过滤和 JOIN 涉及的列估算逻辑扫描字节，再计入 2,048 行向量、算子工作及传回 PG 的结果行数和宽度。整条查询估算把每次源表引用分别计入，使用 PG 计划各层的行数估计聚合和 JOIN 工作。DuckDB 可以对相关子查询去相关，因此估算把每个子计划计入一次。模型按保留行数估算有界 Top-N，并考虑字符串匹配和跨表成员判断。列段按全扫估算，实际执行可利用镜像中的压缩和行组裁剪。[DuckDB 向量执行](https://duckdb.org/docs/2.0/internals/vector) · [子查询去相关](https://duckdb.org/2023/05/26/correlated-subqueries-in-sql#performance) · [DuckDB 行组裁剪](https://duckdb.org/docs/2.0/guides/performance/indexing#zonemaps)

默认用 `prism.cost_pg_units_per_ms = 1000` 换算 PG 代价。新 backend 用 `prism.cost_cold_startup_ms = 70`，首次镜像访问后用 `prism.cost_warm_startup_ms = 4`。这些值取自单表基准，可按部署环境调整。模型在镜像代价上加 15% 余量。`EXPLAIN` 对选中的镜像显示估算方式（`Upper paths` 或 `Whole query`）、预计扫描逻辑字节、镜像耗时和原生总代价。[自动选路实测](benchmarks/auto-routing.zh.md) · [PG 成本单位](https://www.postgresql.org/docs/19/runtime-config-query.html#RUNTIME-CONFIG-QUERY-CONSTANTS)

如果原生计划的无关联标量 `InitPlan` 通过参数化索引扫描反复访问 Heap，Prism 会按 Nest Loop 外侧行数乘以内侧索引扫描行数，估算主计划和此类 `InitPlan` 的回表行数。`Index Only Scan` 和 `Memoize` 不计入。会话参数 `prism.cost_pg_index_heap_tuple_us` 默认每行 `0.35` 微秒，设为 `0` 可关闭这项校准。Prism 将估算回表耗时换算为 PG 代价单位，取它与原生总代价中较大的值进行比较。镜像胜出时，`EXPLAIN` 额外显示 `Native comparison cost` 和 `Estimated repeated heap tuples`。[TPC-H Q11 校准实测](benchmarks/auto-routing.zh.md#q11-的-initplan-成本校准)

估算在本地完成。常规规划和成本比较无需向 Quack 发送 `EXPLAIN`。PG 自身缓存预备语句计划，custom plan 可以按实际参数选择不同路径。首次镜像访问和会话成本配置变化会使现有计划重新规划。显式 `EXPLAIN` 仍可取回 DuckDB 算子树。 [选路回归](../test/cost_routing.py)

### 驱动绑定参数

用驱动的绑定参数 API 传值。SQL `PREPARE/EXECUTE`、驱动的扩展查询协议以及 PostgreSQL 的 generic/custom plan 都走同一路径。参数按每次执行的绑定值转换。已验证的类型包括布尔、整数、`numeric`、`text`、`varchar` 和 UUID。绑定值仍需符合表达式下推规则。

```sql
SET prism.require_mirror = on;
PREPARE order_total(bigint) AS
    SELECT count(*), sum(amount) FROM orders WHERE id >= $1;
EXECUTE order_total(10);
EXECUTE order_total(20);
```

### 查看 DuckDB 算子树

镜像查询的 `EXPLAIN` 在 `PrismMirrorScan` 下显示 `DuckDB Plan`。文本用 PostgreSQL 的箭头和缩进展示父子算子。`EXPLAIN (FORMAT JSON)` 把每个算子作为对象输出，子算子位于 `Plans` 数组。可见信息包括 DuckDB 算子名、过滤条件、扫描对象和估算行数。

```sql
EXPLAIN (VERBOSE) SELECT sum(amount) FROM orders WHERE id >= 10;
EXPLAIN (ANALYZE, FORMAT JSON) SELECT sum(amount) FROM orders WHERE id >= 10;
```

普通 `EXPLAIN` 只获取远端物理计划。`EXPLAIN ANALYZE` 用零行查询检查远端绑定和结果类型，再执行一次远端查询获得算子实际行数和耗时，结果行留在 DuckDB。对于 DuckDB 在规划阶段已确定结果的查询，例如部分 `COUNT(*)`，Prism 会补取物理计划。启用 `SERIALIZE` 或涉及 PG 的 `numeric` 结果计算时，PG 会接收结果行并完成对应计算，DuckDB 子树显示估算计划。补取估算只规划 SQL。如果远端分析请求未返回可用的结果，Prism 会报告错误，避免重发可能已经执行的查询。 [DuckDB 执行剖析](https://duckdb.org/docs/2.0/dev/profiling)

带参数的计划会省略 `Mirror SQL` 字段。算子详情中的过滤条件可能显示实际用于该计划的过滤值。已生成的镜像候选计划在回退时会显示 `Mirror fallback`。规划阶段已被排除的查询直接显示原生计划。 [执行计划回归](../test/explain.py)

### 提交后读取

`prism.max_lag_bytes` 限制的是当前节点 WAL 边界与本库镜像水位的字节差，默认 `-1`。主库使用已刷盘位置，热备使用已重放位置。该差值也受实例上其他事务的 WAL 影响。需要确保某笔已提交的数据已进入镜像时，写入和报表连接应对应同一个逻辑库。

1. 写入连接提交事务后，在主库读取 `SELECT pg_current_wal_insert_lsn();`。这个位置覆盖前一笔提交，可能包含同时发生的其他写入。
2. 报表连接调用 `SELECT prism.wait_until_applied($1::pg_lsn, $2::integer);`，绑定上一步的位置和等待毫秒数。返回 `true` 表示当前节点、当前数据库的 CDC 水位已达标。超时、暂停或 worker 不可用会返回 `false`。传入 `0` 只检查当前状态。
3. 在同一报表连接上用 `SELECT set_config('prism.min_lsn', $1::text, false);` 设置最低水位，再执行报表。开启 `prism.require_mirror` 时，实际执行会重新检查该水位及参与查询的镜像。若镜像在等待完成后重建或变得不可用，这次读取会失败。报告完成后清理 `prism.min_lsn`。

需要在超时时回退到 PostgreSQL 的应用，可以在主库执行事务一致性读取。使用热备上的 PG 回退时，还需确认热备本身已重放到目标位置。WAL 位置只在同一源库的对应 WAL 历史上有效。切换到新时间线或新集群时，重新获取水位。

### 执行失败与权限

普通角色需要原 PG 表或列的 `SELECT` 权限，以及 `duckdb.postgres_role` 对应角色的成员资格。启用 RLS 的表由 PG 执行策略。调用 `prism.wait_until_applied()` 的角色另需 `prism` schema 的 `USAGE` 和函数的 `EXECUTE`。

优先使用镜像时，如果镜像不可用，或远端执行在返回首行前失败，Prism 可以回退到原生计划。严格镜像模式遇到这些情况会返回 `55000`。返回部分结果后远端执行失败，两种模式都报告 `08006`。整数除法错误在两种模式下都保留 PostgreSQL SQLSTATE。应用按报表的幂等性和新鲜度要求决定是否重试。

## pg_duckdb 衔接

Prism 校验已绑定的查询树、各层表是否可读镜像及已知的跨引擎语义差异。只读候选复用 pg_duckdb 的语句检查和 `pgduckdb_get_querydef()`。兼容的 PostgreSQL 内置函数、算术、聚合和窗口表达式由同一个转换器生成 SQL，再由 DuckDB 实际绑定。绑定失败或返回类型不兼容时，按执行模式回退或报错。依赖 PG 会话状态的函数和用户定义的函数留在 PostgreSQL。

生成镜像 SQL 时，衔接补丁按表 OID 写成 `prism_mirror.r_<oid>`，CTE、子查询和别名遵循上游转换器的作用域规则。PG 的原生计划保留原表和列的权限、依赖和回退路径。执行时，Prism 检查所有相关镜像的结构、文件标识、构建状态及 WAL 位置。

衔接补丁还复用 `DuckDBManager` 的连接管理、`ExecuteQuery`、批次读取、取消处理和 DuckDB 值到 PG Datum 的转换。Prism 通过 Quack 将已签名的只读查询发往常驻 worker。直接出现在最外层结果列的整型或 `numeric` 平均值由 DuckDB 计算精确的 `SUM` 和 `COUNT`，再由 PG backend 用原生 `numeric` 除法还原结果和值的小数位数。用这类平均值排序时，DuckDB 用按 PG 规则舍入后的 `numeric` 值作为排序键。直接输出且不参与排序或去重的 `numeric / numeric` 也由 PG 完成除法。计划和 `EXPLAIN` 不含 Quack 凭据。 [PostgreSQL 聚合类型](https://www.postgresql.org/docs/19/functions-aggregate.html)

用于排序和比较的 `AVG` 可在镜像端完成，输入可以是整数表达式或已知精度和小数位数的 `numeric` 列。比较支持 `HAVING` 和标量子查询中的平均值及其加减乘表达式。DuckDB 计算 `SUM(x)` 和非空的 `COUNT(x)`，再用插件注册的精确除法计算平均值。除法按 PG 19 的规则选择小数位数，恰好半值时向远离零的方向舍入。中间和超出 DuckDB 的 `DECIMAL(38,s)` 范围，或平均值无法精确存入 `DECIMAL(38,24)` 时，按镜像查询失败规则处理。 [镜像平均值实现](../src/prism_numeric.c)

整数 `/` 按 PostgreSQL 解析出的 `smallint`、`integer` 或 `bigint` 返回类型下推到 DuckDB 的 `//`。商向零截断，除零和溢出分别返回 SQLSTATE `22012` 和 `22003`。

`EXTRACT` 的已支持日期和时间单位保留 PG 的数值类型和公元前年份。兼容的三参数 `regexp_replace` 使用同一个 DuckDB 函数，并保留 PG 默认的换行匹配行为。涉及正则选择顺序、特有转义或 locale 的表达式可能回退，具体取决于两个引擎的语义。 [PostgreSQL 模式匹配](https://www.postgresql.org/docs/19/functions-matching.html) [DuckDB 正则表达式](https://duckdb.org/docs/2.0/sql/functions/regular_expressions)

受支持的聚合可带 `FILTER (WHERE ...)`，过滤条件也需通过表达式校验。每个聚合保留自己的条件。`AVG(x) FILTER (WHERE p)` 拆分时，`SUM(x)` 和 `COUNT(x)` 都使用同一个 `FILTER (WHERE p)`。`EXPLAIN (VERBOSE)` 的 `Mirror SQL` 可用于核对。 [DuckDB 聚合过滤](https://duckdb.org/docs/current/sql/query_syntax/filter)

会话模式开关变化会使 PostgreSQL 的缓存计划失效。允许带参数的查询保留已校验的查询树，执行时把参数替换为有类型的常量，再经同一个上游转换器生成镜像 SQL。已生成的镜像计划也会在执行时重新检查镜像、权限和会话状态。[Prism 衔接补丁](../patches/pg_duckdb-prism-executor.patch)

## 在 PG 19.0 上对照结果

验收对同一批数据分别执行 PG 原生查询、`duckdb.force_execution` 查询和 `prism.enabled` 查询。结果逐项比较。`EXPLAIN ANALYZE` 检查 pg_duckdb 的 `DuckDBScan` 和 Prism 镜像计划的实际执行，`VERBOSE` 核对远端 SQL。另验证结果列描述、缓存计划、角色权限和 WAL 延迟回退。[验收脚本](../test/routing.py)

| 查询形态 | 已验证的 Prism 行为 |
| --- | --- |
| 列投影、整数比较、确定性排序规则下的文本等值比较、`IS NULL` | 共享 DuckDB 执行 |
| 整数排序、`NULLS FIRST/LAST`、常量 `LIMIT/OFFSET` | 共享 DuckDB 执行 |
| `COUNT`、整型 `COUNT(DISTINCT)`、整型 `SUM/MIN/MAX`、整数分组和受支持的 `HAVING`、聚合 `FILTER` | 共享 DuckDB 执行 |
| 所有输入表均镜像的 `INNER JOIN` 和 `LEFT JOIN` | 共享 DuckDB 执行 |
| 只读非递归 CTE（含 `MATERIALIZED`）、`FROM` 子查询、`row_number()` 窗口、整数 `+`、`-`、`*` | 共享 DuckDB 执行 |
| `CASE`、`COALESCE`、`NULLIF`、`LIKE`、日期比较、`EXTRACT(YEAR …)`、`EXTRACT(MINUTE …)`、`date_trunc('minute', …)`、`length`、`reverse` 和兼容的正则替换 | 共享 DuckDB 执行 |
| `EXISTS`、标量子查询、`IN (SELECT …)`、`IN` 列表、`VALUES`、集合运算 | 已验证的只读形态走共享 DuckDB |
| 可表示的精确数值加减乘和 `SUM`，直接输出的整型或 `numeric` 平均值和 `numeric` 除法 | 共享 DuckDB 扫描和聚合，必要时由 PG 完成最后一步精确除法 |
| 比较条件中的固定精度 `AVG(numeric)`，含标量子查询 | 共享 DuckDB 执行 `SUM/COUNT`、精确除法和比较 |
| 带绑定参数的上述查询，包括带引号的字符串、整数、可精确表示的小数和 NULL | 共享 DuckDB 执行 |
| 同时访问镜像表和未镜像表，包括嵌套 CTE | 回退 |
| 整数 `/`、用户自定义函数、写入型 CTE、仅大小写不同的冲突名称 | 回退 |

镜像选择依据模式、查询形态和运行状态。应用语义回归覆盖绑定协议、generic/custom plan、按 LSN 等待、镜像不可用时的回退及严格模式。[接入验收脚本](../test/application.py)

TPC-H SF 0.01 的 22 条原始 SQL 均通过严格镜像路由，结果与原生 PG 逐行一致。测试覆盖 Q17、Q22 的精确平均值下推、Q17 经 CDC 写入补充记录后的非空结果、聚合 `FILTER` 的远端 SQL，以及平均值舍入和溢出边界。 [TPC-H 小数据回归](../test/tpch.py)

ClickBench 的 100 万行首分片上，全部 43 条原始 SQL 均执行镜像查询。Q27、Q28 和 Q42 的原始结果与 PG 一致。Q18 的原始 SQL 仅按计数排序，给并列项补足排序键后，与 PG 一致。此次验证只比较路由和结果。[ClickBench 基准](benchmarks/clickbench.zh.md)
