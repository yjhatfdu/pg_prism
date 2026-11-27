# 应用接入与查询路由

应用通过 PostgreSQL 协议连接已启用镜像的数据库，使用普通 SQL、驱动参数和原有的表权限。Prism 根据连接所在的数据库选择对应 worker 的 DuckDB 和 Quack 服务，应用沿用 PostgreSQL 的连接地址和端口。[SQL 启用与报表角色](install.md#activate-databases-through-sql)

## 选择读取方式

| 连接设置 | 适用场景 | 查询行为 |
| --- | --- | --- |
| 两个开关均为 `off`，默认 | 业务查询和事务 | 由常规 PG 路径执行。 |
| `SET prism.enabled = on` | 可接受异步数据和 PG 回退的分析 | 符合条件的查询走镜像。镜像过旧、不可用或 SQL 超出支持范围时走常规 PG 路径。 |
| `SET prism.require_mirror = on` | 必须限制在镜像上执行的重报表 | 单独打开即可启用路由。顶层 `SELECT` 读取用户表而无法走镜像时，返回 SQLSTATE `55000`。 |

路由入口是自动提交下的独立只读 `SELECT`。事务块、带锁查询和使用事务级快照的语句保留 PostgreSQL 事务语义。启用 `prism.require_mirror` 时，这些场景里的用户表读取会被拒绝。无表表达式、系统目录和 `prism` 的管理查询可以继续使用，写入使用 PostgreSQL。

把报表连接与事务连接分开。会话设置、`PREPARE` 和最低 WAL 水位都跟物理连接相关。可以在报表连接初始化时设置模式，也可以为实际登录的报表角色设置数据库级默认值，例如 `ALTER ROLE report_user IN DATABASE postgres SET prism.enabled = on;`。交还连接前清理请求写入的 `prism.min_lsn`，并恢复连接应有的两个模式开关。事务块内的 `SET LOCAL` 仍遵循事务读取规则。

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

普通 `EXPLAIN` 只获取远端物理计划。`EXPLAIN ANALYZE` 通常通过一次远端执行获得算子实际行数和耗时，结果行留在 DuckDB。对于 DuckDB 在规划阶段已确定结果的查询，例如部分 `COUNT(*)`，Prism 会补取物理计划。启用 `SERIALIZE` 或涉及 PG 的 `numeric` 结果计算时，PG 会接收结果行并完成对应计算，DuckDB 子树显示估算计划。补取估算只规划 SQL。如果远端分析请求未返回可用的结果，Prism 会报告错误，避免重发可能已经执行的查询。 [DuckDB 执行剖析](https://duckdb.org/docs/2.0/dev/profiling)

带参数的计划会省略 `Mirror SQL` 字段。算子详情中的过滤条件可能显示实际用于该计划的过滤值。已生成的镜像候选计划在回退时会显示 `Mirror fallback`。规划阶段已被排除的查询直接显示原生计划。 [执行计划回归](../test/explain.py)

### 提交后读取

`prism.max_lag_bytes` 限制的是当前节点 WAL 边界与本库镜像水位的字节差，默认 `-1`。主库使用已刷盘位置，热备使用已重放位置。该差值也受实例上其他事务的 WAL 影响。需要确保某笔已提交的数据已进入镜像时，写入和报表连接应对应同一个逻辑库。

1. 写入连接提交事务后，在主库读取 `SELECT pg_current_wal_insert_lsn();`。这个位置覆盖前一笔提交，可能包含同时发生的其他写入。
2. 报表连接调用 `SELECT prism.wait_until_applied($1::pg_lsn, $2::integer);`，绑定上一步的位置和等待毫秒数。返回 `true` 表示当前节点、当前数据库的 CDC 水位已达标。超时、暂停或 worker 不可用会返回 `false`。传入 `0` 只检查当前状态。
3. 在同一报表连接上用 `SELECT set_config('prism.min_lsn', $1::text, false);` 设置最低水位，再执行报表。开启 `prism.require_mirror` 时，实际执行会重新检查该水位及参与查询的镜像。若镜像在等待完成后重建或变得不可用，这次读取会失败。报告完成后清理 `prism.min_lsn`。

需要在超时时回退到 PostgreSQL 的应用，可以在主库执行事务一致性读取。使用热备上的 PG 回退时，还需确认热备本身已重放到目标位置。WAL 位置只在同一源库的对应 WAL 历史上有效。切换到新时间线或新集群时，重新获取水位。

### 执行失败与权限

普通角色需要原 PG 表或列的 `SELECT` 权限，以及 `duckdb.postgres_role` 对应角色的成员资格。启用 RLS 的表由 PG 执行策略。调用 `prism.wait_until_applied()` 的角色另需 `prism` schema 的 `USAGE` 和函数的 `EXECUTE`。

允许回退时，首行返回之前出现远端错误会执行保留的原生计划。如果已返回部分镜像行，后续远端错误直接报告，查询不会混合两条执行路径的结果。只允许镜像时，启动阶段的失败通过 `55000` 返回，部分结果后的连接失败通过 `08006` 返回。应用按报表的幂等性和新鲜度要求决定是否重新执行。

## pg_duckdb 衔接

Prism 遍历已绑定的 PostgreSQL 查询树，校验表达式与各层基础关系，把查询树副本交给上游 `pgduckdb_get_querydef()`。生成镜像 SQL 时，衔接补丁把通过校验的表 OID 映射为 `prism_mirror.r_<oid>`，并为精确数值字面量、整数转 `numeric`、日期年份提取和精确数值结果保留 PostgreSQL 语义。CTE、子查询和别名仍由上游转换器按查询作用域处理。PG 的原生计划保留原表和列的权限、依赖和回退路径。执行时，Prism 检查所有相关镜像的结构、文件标识、构建状态及 WAL 位置。

衔接补丁还复用 `DuckDBManager` 的连接管理、`ExecuteQuery`、批次读取、取消处理和 DuckDB 值到 PG Datum 的转换。Prism 通过 Quack 将已签名的只读查询发往常驻 worker。直接出现在最外层结果列、且不参与排序或去重的整型或 `numeric` 平均值由 DuckDB 计算精确的 `SUM` 和 `COUNT`，再由 PG backend 用原生 `numeric` 除法完成计算。相同位置的 `numeric / numeric` 也由 PG 完成除法。计划和 `EXPLAIN` 不含 Quack 凭据。 [PostgreSQL 聚合类型](https://www.postgresql.org/docs/19/functions-aggregate.html)

用于小数比较的 `AVG(numeric)` 可在镜像端完成，包括 `HAVING` 和标量子查询中的平均值及其加减乘表达式。输入为已知精度和小数位数的 `numeric` 列。DuckDB 计算 `SUM(x)` 和非空的 `COUNT(x)`，再用插件注册的精确除法计算平均值。除法按 PG 19 的规则选择小数位数，恰好半值时向远离零的方向舍入。中间和超出 DuckDB 的 `DECIMAL(38,s)` 范围，或平均值无法精确存入 `DECIMAL(38,24)` 时，按镜像查询失败规则处理。 [镜像平均值实现](../src/prism_numeric.c)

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
| `CASE`、`COALESCE`、`NULLIF`、`LIKE`、日期比较、有限日期的 `EXTRACT(YEAR …)`、部分 `SUBSTRING` | 共享 DuckDB 执行 |
| `EXISTS`、标量子查询、`IN (SELECT …)`、`IN` 列表、`VALUES`、集合运算 | 已验证的只读形态走共享 DuckDB |
| 可表示的精确数值加减乘和 `SUM`，直接输出的整型或 `numeric` 平均值和 `numeric` 除法 | 共享 DuckDB 扫描和聚合，必要时由 PG 完成最后一步精确除法 |
| 比较条件中的固定精度 `AVG(numeric)`，含标量子查询 | 共享 DuckDB 执行 `SUM/COUNT`、精确除法和比较 |
| 带绑定参数的上述查询，包括带引号的字符串、整数、可精确表示的小数和 NULL | 共享 DuckDB 执行 |
| 同时访问镜像表和未镜像表，包括嵌套 CTE | 回退 |
| 整数 `/`、用户自定义函数、写入型 CTE、仅大小写不同的冲突名称 | 回退 |

镜像选择依据模式、查询形态和运行状态。应用语义回归覆盖绑定协议、generic/custom plan、按 LSN 等待、镜像不可用时的回退及严格模式。[接入验收脚本](../test/application.py)

TPC-H SF 0.01 的 22 条原始 SQL 均通过严格镜像路由，结果与原生 PG 逐行一致。测试覆盖 Q17、Q22 的精确平均值下推、Q17 经 CDC 写入补充记录后的非空结果、聚合 `FILTER` 的远端 SQL，以及平均值舍入和溢出边界。 [TPC-H 小数据回归](../test/tpch.py)
