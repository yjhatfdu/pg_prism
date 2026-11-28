# Changelog / 变更记录

## Unreleased / 待发布

- Build and test packages against source-built PostgreSQL 18.7 and 19.0 on
  Darwin arm64, Linux amd64, and Linux arm64.
- Honor the output plugin allowlist introduced in later PostgreSQL 18
  releases using the Prism worker's own session.
- Give both PostgreSQL modules one private DuckDB 2.0.1 library. Pin the
  signed Quack and httpfs assets by platform. Link the macOS adapter's LZ4
  statically and resolve Linux runtime libraries from the host.
- Verify the payload and runtime requirements before installation. Restore
  the previous module and SQL files on ordinary installation failures.
- Adopt the PostgreSQL License for original pg_prism code and include
  dependency notices and the package build manifest.

- 在 Darwin arm64、Linux amd64 和 Linux arm64 上为源码构建的 PostgreSQL
  18.7 和 19.0 制作安装包并验收。
- 在 Prism worker 会话中适配 PostgreSQL 18 后续小版本引入的输出插件允许列表。
- 两个 PG 模块共用一份私有 DuckDB 2.0.1 动态库。按平台固定 Quack 和 httpfs
  签名文件。macOS 的适配器静态链接 LZ4，Linux 运行库由宿主系统提供。
- 安装前核对包内容及运行环境。遇到常规安装错误时恢复已有模块和 SQL 文件。
- 原创 pg_prism 代码采用 PostgreSQL License，包内附依赖许可声明和构建清单。
