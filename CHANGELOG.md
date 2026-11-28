# Changelog / 变更记录

## Initial release (unreleased) / 首次发布（准备中）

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
