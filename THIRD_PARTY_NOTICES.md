# Third-party notices / 第三方许可声明

The original pg_prism code uses the [PostgreSQL License](LICENSE). The
components below keep their upstream licenses. See [licenses/](licenses/).

pg_prism 的原创代码采用 PostgreSQL License。以下组件保留上游许可，
随附声明见 `licenses/`。

| Component / 组件 | Source and scope / 来源与范围 |
| --- | --- |
| PostgreSQL | [PostgreSQL License](licenses/PostgreSQL.txt). PostgreSQL-derived code in the adapter and the exact PostgreSQL build's notice carried by each bundle. / 适配补丁中源自 PostgreSQL 的代码及包内对应构建版本的声明。 |
| pg_duckdb | [MIT](licenses/pg_duckdb.txt). The patched module is based on [pg_duckdb 1.2.2](https://github.com/duckdb/pg_duckdb/tree/4e921ffbe4a16b3caec6cf24ca0151fa9d88032d). / 补丁模块的上游版本。 |
| DuckDB | [MIT](licenses/DuckDB.txt). The [DuckDB 2.0.1](https://github.com/duckdb/duckdb/releases/tag/v2.0.1) shared library. Bundles collect vendored license notices from the pinned DuckDB source. / 官方动态库及固定源码版本的第三方声明。 |
| Quack | [MIT](licenses/Quack.txt). The signed extension from [this upstream revision](https://github.com/duckdb/duckdb-quack/tree/3bc63c01f80a13d57ca02a721dd13908c1d934c1). / 官方签名扩展的对应源码。 |
| httpfs | [MIT](licenses/httpfs.txt). The signed extension from [this upstream revision](https://github.com/duckdb/duckdb-httpfs/tree/f71cfdb4bff85b9e15b1f3b842d9aa395aff0167). / 官方签名扩展的对应源码。 |
| LZ4 | [BSD-2-Clause](licenses/LZ4.txt) for the library code. The adapter links the static library on macOS and uses the system library on Linux. / LZ4 库代码，macOS 静态链接，Linux 使用系统动态库。 |
| OpenSSL | Quack and httpfs declare OpenSSL in their build dependencies. / Quack 和 httpfs 的构建依赖。[Apache-2.0](licenses/OpenSSL.txt) |
| curl | Quack and httpfs declare curl in their build dependencies. The upstream notice and the ISC notice for curl's address conversion code come from the source revision linked here. / Quack 和 httpfs 的构建依赖。curl 主许可和地址转换代码的 ISC 声明取自此处链接的源码提交。[curl license](licenses/curl.txt) · [ISC notice](licenses/curl-ISC.txt) · [Upstream source](https://github.com/curl/curl/tree/23256cf755a998b633bd86b91e0c371ee29133df) |
| zlib | zlib 1.3.2 is present in the Linux amd64 and arm64 httpfs binaries. / Linux amd64 和 arm64 的 httpfs 二进制包含 zlib 1.3.2。[zlib license](licenses/zlib.txt) |

The build manifest records the source revisions and hashes of the bundled
DuckDB assets. The signed extension repositories publish their direct build
dependencies in `vcpkg.json`. The provenance of the redistributed binaries
is the pinned upstream artifact. A complete component inventory of each
upstream prebuilt extension has yet to be verified.

构建清单记录随包 DuckDB 资产的来源提交和校验和。签名扩展的上游仓库在
`vcpkg.json` 列出了直接构建依赖。随包分发的二进制来自固定的上游产物。
每个上游预编译扩展的完整组件清单尚待核实。
