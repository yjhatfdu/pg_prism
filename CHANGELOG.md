# Changelog / 变更记录

## 0.1.11 · CDC batch writes / CDC 批量写入

- Choose the DuckDB write statement per table and CDC batch. Insert-only
  batches use `INSERT`, delete-only batches use `DELETE`, and update or mixed
  batches use `MERGE` with the full primary key.
- Mirror updates treat `+0.0` and `-0.0` as equal for `real` and
  `double precision`. A sign-only change may retain the previous sign.
- Package CI verifies statement selection, same-key delete and reinsert
  across transactions, floating-point values, restart, and `TRUNCATE`.

- 按表和 CDC 批次选择 DuckDB 写入语句。纯插入用 `INSERT`，纯删除用
  `DELETE`，更新和混合批次按完整主键执行 `MERGE`。
- 镜像更新将 `real` 和 `double precision` 的 `+0.0` 与 `-0.0` 视为
  同一数值。只改变零的符号时，镜像可能保留原符号。
- 打包 CI 验证写入分流、跨事务同键删再插、浮点值、重启和 `TRUNCATE`。

## 0.1.10 · Hybrid query routing / 混合查询路由

- Push supported fact-table aggregates to DuckDB before joining unmirrored
  lookup tables or evaluating scalar lookups in PostgreSQL.
- For reports grouped by a lookup name, aggregate by join key in DuckDB and
  combine matching names in PostgreSQL. The rewrite preserves exact
  averages, aggregate filters, HAVING, and left-join NULL groups.
- Extend pushdown for reporting SQL, including supported percentile
  aggregates, calendar grouping, case-insensitive matching, and rounded
  averages in HAVING.

- 支持先在 DuckDB 汇总事实表，再由 PostgreSQL 关联未镜像的字典表或执行标量查找。
- 按字典名称分组时，DuckDB 先按关联键聚合，PostgreSQL 再合并同名分组，
  保留精确平均值、聚合过滤、HAVING 和左连接的 NULL 分组语义。
- 扩展报表 SQL 的下推范围，覆盖支持的百分位聚合、日历分组、不区分大小写的匹配，
  以及 HAVING 中的平均值舍入。

## 0.1.9 · Initial release / 首次正式发布

- Register PostgreSQL Heap tables through SQL. Each database worker builds
  local DuckDB mirrors and applies committed changes from its logical slot.
- Route eligible analytical queries to the mirrors. Integer division keeps
  PostgreSQL result types and error codes. Cost-based routing is experimental.
- Build and install with a verifiable offline dependency cache. CI tests
  packages for PostgreSQL 18.7 and 19.0 on Darwin arm64, Linux amd64, and
  Linux arm64. Packages include DuckDB 2.0.1, Quack, and httpfs.
- The project uses the PostgreSQL License for its original code. Packages
  include third-party notices and a build manifest.

- 通过 SQL 登记 PostgreSQL Heap 表。每库的 worker 构建本地 DuckDB
  镜像，并从逻辑槽同步已提交的变更。
- 将符合条件的分析查询路由到镜像。整数除法保留 PostgreSQL 的返回类型和
  错误码。按代价选路是试验性功能。
- 支持通过可校验的离线依赖缓存构建和安装。CI 在 Darwin arm64、Linux amd64
  和 Linux arm64 上验收 PostgreSQL 18.7 和 19.0 的安装包。包中包含 DuckDB
  2.0.1、Quack 和 httpfs。
- 原创代码采用 PostgreSQL License。安装包附带第三方许可声明和构建清单。
