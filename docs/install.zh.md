# 安装 pg_prism

[English](install.md) · [快速开始](quickstart.zh.md)

## 构建依赖

用 PGXS 从源码构建时，准备 PostgreSQL 18 或 19 及服务端开发头文件、GNU Make、C 编译器，以及 DuckDB 2.0.1 的 C 头文件和动态库。使用目标 PostgreSQL 实例对应的 `pg_config`。[CI 安装包](#构建与安装-ci-包)对应源码构建的 PostgreSQL 18.7 和 19.0。

pg_duckdb 1.2.2 使用同一套 PostgreSQL 和 DuckDB 动态库。透明查询路由和 Quack 客户端的自动加载需要应用 [Prism 适配补丁](../patches/pg_duckdb-prism-executor.patch)。该补丁在提交 `4e921ffbe4a16b3caec6cf24ca0151fa9d88032d` 上验证。[PostgreSQL PGXS 文档](https://www.postgresql.org/docs/19/extend-pgxs.html)

### 平台与 DuckDB 发布文件

在目标 PostgreSQL 架构的原生环境中构建。下载对应归档并核对 SHA-256，归档内含动态库和 C 头文件。Makefile 按 DuckDB 平台标识获取 Quack 和 httpfs。[DuckDB 2.0.1 下载与校验和](https://github.com/duckdb/duckdb/releases/expanded_assets/v2.0.1) · [DuckDB 扩展分发](https://duckdb.org/docs/2.0/extensions/extension_distribution)

| 目标 | DuckDB 平台 | 动态库归档 | CI 验收环境 |
| --- | --- | --- | --- |
| Darwin aarch64（`arm64`） | `osx_arm64` | `duckdb-shared-libs-osx-arm64.tar.gz` | macOS 26 arm64 |
| Linux amd64（`x86_64`、glibc） | `linux_amd64` | `duckdb-shared-libs-linux-amd64.tar.gz` | Ubuntu 24.04 x86-64 |
| Linux aarch64（`arm64`、glibc） | `linux_arm64` | `duckdb-shared-libs-linux-arm64.tar.gz` | Ubuntu 24.04 arm64 |

安装时以每份包的 `BUILD-MANIFEST.txt` 所列平台要求为准。CI 的 macOS 链接目标为 15.0，验收环境为 macOS 26。在 Ubuntu 24.04 上构建的 Linux 模块需要 glibc 2.38 或以上版本，以及宿主系统的 C++ 运行库和 `liblz4.so.1`。Ubuntu 可按需安装 `libstdc++6` 和 `liblz4-1`。Alpine/musl 和使用旧版 glibc 的发行版需要单独构建和验收。

在 Apple Silicon 上，DuckDB 2.0.1 官方 Linux amd64 CLI 在 OrbStack 的 Rosetta 模式下拒绝了签名有效的 Quack 和 httpfs。切换到 OrbStack 的备用仿真后，原样的二进制和扩展文件通过了签名校验并成功加载。GitHub 工作流的 Linux amd64 作业使用原生 x86-64 runner。[OrbStack Rosetta 设置](https://docs.orbstack.dev/settings#use-rosetta-to-run-intel-code)

### 构建带适配补丁的 pg_duckdb

在可写目录中运行以下命令。将路径分别设为 PostgreSQL 安装目录下的 `pg_config`、解压得到的 DuckDB 2.0.1 动态库和头文件目录，以及 pg_prism 源码目录。如果 DuckDB 动态库和头文件解压到了同一目录，两个 DuckDB 路径都填该目录。

```sh
export PG_CONFIG=/path/to/pg19/bin/pg_config
export DUCKDB_LIBDIR=/path/to/duckdb/lib
export DUCKDB_INCLUDEDIR=/path/to/duckdb/include
prism_src=/path/to/pg_prism

"$PG_CONFIG" --version
git clone --depth 1 --branch v1.2.2 --recurse-submodules --shallow-submodules \
  https://github.com/duckdb/pg_duckdb.git
git -C pg_duckdb apply "$prism_src/patches/pg_duckdb-prism-executor.patch"
```

用 pg_duckdb 的 PGXS Makefile 构建并安装已打补丁的模块。以下参数让构建使用 DuckDB 发布版动态库及固定版本子模块中的头文件。此步骤还需要 C++17 编译器、`pkg-config` 和 LZ4 开发包。

```sh
case "$(uname -s)" in
  Darwin) shared_lib=libduckdb.dylib; cxx_runtime=-lc++; library_rpath=@loader_path ;;
  Linux)  shared_lib=libduckdb.so; cxx_runtime=-lstdc++; library_rpath="'\$\$ORIGIN'" ;;
esac

pg_libdir=$("$PG_CONFIG" --pkglibdir)
build_lib="$PWD/pg_duckdb/third_party/duckdb/build/release/src"
mkdir -p "$build_lib"
cp "$DUCKDB_LIBDIR/$shared_lib" "$build_lib/$shared_lib"
flags="-Wl,-rpath,$library_rpath -L$build_lib -lduckdb $cxx_runtime $(pkg-config --libs liblz4)"

make -C pg_duckdb PG_CONFIG="$PG_CONFIG" FULL_DUCKDB_LIB="$build_lib/$shared_lib" PG_DUCKDB_LINK_FLAGS="$flags"
make -C pg_duckdb PG_CONFIG="$PG_CONFIG" FULL_DUCKDB_LIB="$build_lib/$shared_lib" PG_DUCKDB_LINK_FLAGS="$flags" install
```

## 构建并安装 pg_prism

沿用同一个 `PG_CONFIG` 和 DuckDB C 头文件。链接 pg_duckdb 安装步骤放入 PostgreSQL 模块目录的 DuckDB 动态库。

```sh
make -C "$prism_src" DUCKDB_LIBDIR="$pg_libdir"
make -C "$prism_src" DUCKDB_LIBDIR="$pg_libdir" install
```

默认构建通过 curl 和 gzip 从 DuckDB 扩展仓库获取适用于 2.0.1 的签名版 Quack 和 httpfs，缓存位于源码目录内。如果自动识别的平台名称有差异，将 `DUCKDB_PLATFORM` 设置为 DuckDB 的 `PRAGMA platform;` 返回值。离线打包时，将 `DUCKDB_BUNDLE_DIR` 指向同时包含目标版本和架构的 `quack.duckdb_extension` 与 `httpfs.duckdb_extension` 的目录。

```sh
make -C "$prism_src" DUCKDB_LIBDIR="$pg_libdir" DUCKDB_BUNDLE_DIR=/path/to/signed-extensions
make -C "$prism_src" DUCKDB_LIBDIR="$pg_libdir" DUCKDB_BUNDLE_DIR=/path/to/signed-extensions DESTDIR=/path/to/package-root install
```

扩展文件安装在 `$(pg_config --sharedir)/extension/pg_prism/`，这也是 `prism.extension_directory` 的默认值。pg_prism 和打过补丁的 pg_duckdb 都按路径加载这些签名文件。安装完成后，PG 启动和 Prism 查询都可离线运行。

按上述方式安装后，两模块通过 Darwin 的 `@loader_path` 或 Linux 的 `$ORIGIN` 在模块同目录查找 DuckDB。只需在 `$(pg_config --pkglibdir)` 安装一份动态库。部署时使用同一 DuckDB 版本和平台的库与扩展文件。已有实例使用不兼容的 DuckDB 动态库时，为这套包使用单独的 PostgreSQL 安装。

如果已有单独管理的 DuckDB 扩展目录，可以显式配置 `prism.extension_directory`。将两个扩展文件放在同一层目录下即可按默认方式加载。复用 DuckDB 的版本化缓存目录时，同时配置 `duckdb.extension_directory`，并使用原安装仓库登记对应插件。

## 启用 PostgreSQL

在 PostgreSQL 配置的 `shared_preload_libraries` 中加入 `pg_duckdb` 和 `pg_prism`，保留已有的预加载项，然后重启实例。预加载完成后，各数据库可独立在线启用。[独立集群示例](quickstart.zh.md#1-安装并启动-postgresql)

PostgreSQL 19 默认的 `wal_level = replica` 会在创建第一个逻辑槽时启用逻辑 WAL，可用 `SHOW effective_wal_level` 查询当前级别。Prism worker 在自己的会话中放行其输出插件，实例的 `output_plugin_libraries` 可沿用默认配置。[PostgreSQL 19 逻辑解码](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html)

PostgreSQL 18 需要在主库的 `postgresql.conf` 设置 `wal_level = logical`，重启后用 `SHOW wal_level` 确认，再登记镜像。有物理备库时，主库生成的逻辑 WAL 也供备库上的 Prism 本地逻辑槽使用。PostgreSQL 18.7 也支持 `output_plugin_libraries`，Prism 在 worker 会话中配置其解码插件，实例可沿用默认允许列表。[PostgreSQL 18 WAL 配置](https://www.postgresql.org/docs/18/runtime-config-wal.html) · [PostgreSQL 18 输出插件配置](https://www.postgresql.org/docs/18/runtime-config-replication.html#GUC-OUTPUT-PLUGIN-LIBRARIES)

### 通过 SQL 按库启用

将 `prism.database` 和 `prism.databases` 留空即可使用自动启用模式。以超级用户连接到目标 UTF-8 数据库，注册源表。

```sql
CREATE EXTENSION pg_prism CASCADE;
SELECT prism.create_mirror('orders');
SELECT source, state, reason FROM prism.status;
```

首张镜像登记提交后，实例 launcher 启动该库的 worker。强制读取镜像前，等到 `state = 'ready'`。后续启用的数据库使用同样的 SQL，并拥有独立的 worker、逻辑槽和 Quack 监听器。实例启动时 launcher 会发现现有登记，热备库也会随着 WAL 重放发现登记。[恢复与物理热备](operations.md#物理热备)

默认情况下，Quack 绑定 loopback 地址时由操作系统分配 TCP 端口。worker 通过 PostgreSQL 共享内存向本库的 backend 发布实际端点，并在服务端日志记录地址。worker 重启时端点可能变化。

镜像目录默认为 PGDATA 旁的 `<PGDATA>.pg_prism`，使 DuckDB 文件位于 PostgreSQL 基础备份范围之外。PostgreSQL 服务账号需要有该目录的写权限，或能在 PGDATA 的父目录创建目录。使用专用磁盘或已有镜像时，可将 `prism.directory` 设为 PGDATA 外已有可写目录的绝对路径。

为每个有活跃镜像的数据库在 `max_replication_slots` 中预留一个逻辑槽。在 `max_worker_processes` 中为每个启用的数据库预留一个进程，并为实例 launcher 另预留一个，同时考虑 PostgreSQL 的其他后台任务。

### 可选的固定数据库列表

现有部署可用 `prism.database` 指定一个数据库，或用 `prism.databases` 指定按顺序排列的逗号分隔列表。列表中含空格或逗号的库名须用双引号括起。默认 `prism.quack_port = 0` 使各 worker 自动分配端口。非零值会按列表顺序分配连续端口。同一主机有多个采用此配置的实例时，需分别预留端口。列表和端口配置在 PostgreSQL 启动时生效。

### 报表角色

要让已有报表角色使用透明路由，创建一个授予 DuckDB 访问资格的角色，授予成员身份及 PostgreSQL 源表的读取权限。

```sql
CREATE ROLE prism_analytics NOLOGIN;
GRANT prism_analytics TO report_reader;
GRANT SELECT ON orders TO report_reader;
```

在 PostgreSQL 配置中设置 `duckdb.postgres_role = 'prism_analytics'`，然后重启使其生效。需要等待 WAL 水位的角色还需拥有 `prism` schema 的 `USAGE` 权限和函数 `prism.wait_until_applied(pg_lsn, integer)` 的 `EXECUTE` 权限。会话接入方式见[查询路由与应用接入](query-routing.md)。

按代价自动选路是默认关闭的试验性选项。报表连接先启用 Prism 查询路由，再显式开启此选项。[按代价选择执行路径](query-routing.md#按代价选择执行路径试验性)

## 升级现有实例

停止 PostgreSQL，再安装新版本的 pg_prism、配套 pg_duckdb 适配模块和随附扩展。物理备库也要同步更新。如需从固定配置迁移到 SQL 自动启用，本次部署时移除 `prism.database` 和 `prism.databases`。各节点沿用原 `prism.directory` 可复用兼容的镜像和槽。

升级到扩展表达式下推时，用当前适配补丁重新构建 pg_duckdb。精确数值转换及结果回传依赖配套的适配器。

二进制发布版本记录在归档名和构建清单中。SQL 扩展版本已是 `0.1.8` 的库只需更新二进制并重启 PostgreSQL。用新二进制启动后，在 SQL 扩展版本早于 `0.1.8` 的每个可写库中执行升级。

```sql
ALTER EXTENSION pg_prism UPDATE TO '0.1.8';
```

升级会保留已有的镜像登记，并记录自动发现所需的启用信息。物理备库通过 WAL 重放接收扩展升级和启用信息。早于 0.1.5 格式的本地镜像会重建一次。

通过 `pg_available_extensions` 确认 PostgreSQL 能看到扩展的安装文件。镜像一直未就绪时，检查 `prism.node_status` 和 PostgreSQL 日志。[镜像运维](operations.md)

## 构建与安装 CI 包

[打包工作流](../.github/workflows/build-package.yml)在 `macos-26`、`ubuntu-24.04` 和 `ubuntu-24.04-arm` 上从源码构建 PostgreSQL 18.7 和 19.0。工作流先验证安装器的兼容检查和失败回滚，再将归档安装到对应的 PostgreSQL，验收查询路由、CDC、`EXPLAIN`、预备语句、多库启用、重启及热备。通过后将归档及 SHA-256 文件上传为 Actions artifacts。

也可在仓库根目录执行同一套流程。准备 C++17 编译器、bison、flex、LZ4 和 zlib 开发包、Git、curl 和 Python 3。示例中的构建目录由脚本创建。

```sh
tools/build-package.sh 18.7 "$PWD/results/ci/local-pg18.7"
```

选择与 PostgreSQL 小版本及 CPU 架构对应的归档，将归档与校验文件置于同一目录。核对校验和，并在安装前停止目标实例。macOS 使用 `shasum -a 256 -c` 核对校验和。

```sh
archive=pg_prism-0.1.9-dev-pg18.7-linux-amd64.tar.gz
sha256sum -c "$archive.sha256"
tar -xzf "$archive"
"./${archive%.tar.gz}/install.sh" /path/to/pg_config
```

使用有权写入两个 PostgreSQL 安装目录的账户。安装器会检查 PostgreSQL 版本、平台、运行库和包内文件的校验和。安装过程中遇到错误会从临时备份恢复已替换的文件。若需要在成功安装后回滚，请保留之前的兼容安装包或安装文件备份。

两个 PostgreSQL 模块通过相对路径加载 `$(pg_config --pkglibdir)/pg_prism/` 中同一份 DuckDB 2.0.1 动态库。父目录中已有的 DuckDB 文件会保留。macOS 适配器静态链接 LZ4，Linux 使用宿主系统的 LZ4 和 C++ 运行库。Quack 和 httpfs 安装到 `$(pg_config --sharedir)/extension/pg_prism/`。构建时校验对应平台官方文件的哈希，DuckDB 加载时检查签名。

## GitHub 发布准备

标签构建要求检出目录干净，并且标签与 `v<VERSION>` 一致。发布预览版时，使用该标签对应 CI 矩阵验收通过的归档及校验文件。包内的 `BUILD-MANIFEST.txt` 记录各组件版本、源码提交、上游二进制校验和及最低平台要求。[变更记录](../CHANGELOG.md) · [第三方许可声明](../THIRD_PARTY_NOTICES.md)

发布前在 GitHub 仓库中启用私下漏洞报告，并确认 Security 页签提供报告入口。[安全政策](../SECURITY.md) · [GitHub 私下漏洞报告](https://docs.github.com/en/code-security/security-advisories/working-with-repository-security-advisories/configuring-private-vulnerability-reporting-for-a-repository)
