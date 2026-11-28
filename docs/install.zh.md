# 安装 pg_prism

[English](install.md) · [快速开始](quickstart.zh.md)

## 构建与安装

准备 GNU Make、C 和 C++17 编译器、Git、`pkg-config`、LZ4 开发文件，以及 PostgreSQL 18 或 19 的服务端开发文件。选用目标 PostgreSQL 安装的 `pg_config`。

```sh
export PG_CONFIG=/path/to/postgresql/bin/pg_config
make download-deps
make -j4
make install
```

也可以用 `export PGXS=/path/to/pgxs.mk` 选择目标安装。`make install` 需要 PostgreSQL 安装目录的写权限。升级现有安装前先停止 PostgreSQL。

`make download-deps` 需要 curl、gzip 和 `shasum`，可以在没有 PostgreSQL 或编译器的机器上执行。它把固定版本的 pg_duckdb 和 DuckDB 源码、DuckDB 2.0.1 动态库、Quack 和 httpfs 签名文件缓存到 `.prism-deps/`。构建时校验依赖、自动应用 Prism 补丁，并编译两个 PG 模块。两个模块共享 `$(pg_config --pkglibdir)/pg_prism/` 里的 DuckDB 动态库，签名扩展安装到 `$(pg_config --sharedir)/extension/pg_prism/`。

### 离线构建

在联网机器上为**目标平台**生成依赖归档。macOS ARM 用 `osx_arm64`，Linux ARM 用 `linux_arm64`，Linux x86-64 用 `linux_amd64`。以下以 Linux x86-64 为例。

```sh
make archive-deps DEPS_PLATFORM=linux_amd64
```

将源码及 `.prism-deps/` 下生成的归档复制到已准备好构建工具和 PostgreSQL 开发文件的目标机，在源码根目录解包。

```sh
mkdir -p .prism-deps/linux_amd64
tar -xzf /path/to/pg_prism-deps-linux_amd64.tar.gz -C .prism-deps/linux_amd64
export PG_CONFIG=/path/to/postgresql/bin/pg_config
make -j4
make install
```

构建和安装都读取本地缓存。目标机没有编译环境时，可以使用[匹配的二进制安装包](#构建与安装-ci-包)。

### 复用已有的 DuckDB 安装

指定 `DUCKDB_LIBDIR` 和 `DUCKDB_INCLUDEDIR` 可通过 PGXS 单独构建 pg_prism。此时需要安装应用了 [Prism 补丁](../patches/pg_duckdb-prism-executor.patch)的 pg_duckdb 1.2.2，让两个模块使用同一份 DuckDB 2.0.1 动态库。离线构建再用 `DUCKDB_BUNDLE_DIR` 指向匹配的 Quack 和 httpfs 签名文件。若服务端使用独立的扩展目录，可配置 `prism.extension_directory`。

## 启用 PostgreSQL

在 PostgreSQL 配置的 `shared_preload_libraries` 中加入 `pg_duckdb` 和 `pg_prism`，保留已有的预加载项，然后重启实例。预加载完成后，各数据库可独立在线启用。[独立集群示例](#启动临时集群)

PostgreSQL 19 默认的 `wal_level = replica` 会在创建第一个逻辑槽时启用逻辑 WAL，可用 `SHOW effective_wal_level` 查询当前级别。Prism worker 在自己的会话中放行其输出插件，实例的 `output_plugin_libraries` 可沿用默认配置。[PostgreSQL 19 逻辑解码](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html)

PostgreSQL 18 需要在主库的 `postgresql.conf` 设置 `wal_level = logical`，重启后用 `SHOW wal_level` 确认，再登记镜像。有物理备库时，主库生成的逻辑 WAL 也供备库上的 Prism 本地逻辑槽使用。PostgreSQL 18.7 也支持 `output_plugin_libraries`，Prism 在 worker 会话中配置其解码插件，实例可沿用默认允许列表。[PostgreSQL 18 WAL 配置](https://www.postgresql.org/docs/18/runtime-config-wal.html) · [PostgreSQL 18 输出插件配置](https://www.postgresql.org/docs/18/runtime-config-replication.html#GUC-OUTPUT-PLUGIN-LIBRARIES)

### 启动临时集群

以普通系统用户运行下列命令。它会通过私有 Unix socket 启动 PostgreSQL，并进入 `psql`。

```sh
pg_bin=$("$PG_CONFIG" --bindir)
demo=$(mktemp -d /tmp/prism-demo.XXXXXX)
mkdir "$demo/socket"
"$pg_bin/initdb" -D "$demo/data" --locale=C --encoding=UTF8 --auth=trust
cat >> "$demo/data/postgresql.conf" <<EOF
listen_addresses = ''
unix_socket_directories = '$demo/socket'
shared_preload_libraries = 'pg_duckdb,pg_prism'
EOF
case "$("$PG_CONFIG" --version)" in
  "PostgreSQL 18."*) printf '%s\n' 'wal_level = logical' >> "$demo/data/postgresql.conf" ;;
esac
"$pg_bin/pg_ctl" -D "$demo/data" -l "$demo/postgres.log" -w start
"$pg_bin/psql" -X -h "$demo/socket" -d postgres -v ON_ERROR_STOP=1
```

结束后用 `\q` 退出 `psql`，执行 `"$pg_bin/pg_ctl" -D "$demo/data" -m fast -w stop` 停止集群。临时集群文件在 `$demo` 下。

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

最低平台要求以包内的 `BUILD-MANIFEST.txt` 为准。macOS arm64 的 CI 构建以 15.0 为链接目标，在 macOS 26 上验收。Ubuntu 24.04 构建的 Linux 安装包需要 glibc 2.38 或以上、系统 C++ 运行库和 `liblz4.so.1`。Alpine/musl 需单独构建。在 Apple Silicon 上，Linux amd64 的 DuckDB 2.0.1 在 OrbStack 的 QEMU 后端通过了扩展签名校验，Rosetta 会拒绝同一批签名文件。验收该平台时可使用原生 runner 或 QEMU。[OrbStack Rosetta 设置](https://docs.orbstack.dev/settings#use-rosetta-to-run-intel-code)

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
