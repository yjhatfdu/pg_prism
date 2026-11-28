# 快速开始

[English](quickstart.md) · [项目概览](../README.zh.md)

为一张 PostgreSQL Heap 表创建镜像，确认分析查询走 Prism，再验证一笔已提交的更新能同步到镜像。

## 1. 安装并启动 PostgreSQL

安装 pg_prism 和配套的 pg_duckdb 适配器。预览版安装包对应 PostgreSQL 18.7 和 19.0。将 `PG_CONFIG` 指向目标 PostgreSQL 的 `pg_config`。[安装包](install.zh.md#构建与安装-ci-包) · [从源码构建](install.zh.md)

在 shell 中用当前普通用户启动独立的演示集群。演示使用私有临时目录内的 Unix socket 连接。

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

使用已有实例时，将 `pg_duckdb` 和 `pg_prism` 加入 `shared_preload_libraries`。PostgreSQL 18 还需在重启前设置 `wal_level = logical`。PostgreSQL 19 可在默认 `wal_level = replica` 下随首个逻辑槽启用逻辑解码。重启后以超级用户连接 UTF-8 数据库。[实例配置与部署](install.zh.md#启用-postgresql)

## 2. 登记镜像

在开启自动提交的 `psql` 中执行下列语句。

```sql
CREATE EXTENSION IF NOT EXISTS pg_prism CASCADE;
CREATE SCHEMA prism_demo;

CREATE TABLE prism_demo.orders (
    id bigint PRIMARY KEY,
    amount bigint NOT NULL
);

INSERT INTO prism_demo.orders VALUES (1, 10), (2, 20), (3, 30);
SELECT prism.create_mirror('prism_demo.orders');

SELECT source, state, reason, snapshot_rows
FROM prism.status
WHERE source = 'prism_demo.orders'::regclass
\watch 1
```

登记提交后启动 worker。看到 `state` 为 `ready` 且 `snapshot_rows` 为 `3` 时按 Ctrl+C，回到同一个 `psql` 提示符。镜像一直未就绪时，查看 `reason`、`SELECT * FROM prism.node_status;` 和服务端日志。

## 3. 确认查询走镜像

```sql
SET prism.require_mirror = on;

SELECT sum(amount) AS total FROM prism_demo.orders;
EXPLAIN (ANALYZE, COSTS OFF)
SELECT sum(amount) FROM prism_demo.orders;
```

合计为 `60`。计划会显示 `Custom Scan (PrismMirrorScan)`、`Execution: Shared DuckDB via pg_duckdb and Quack` 和 DuckDB 算子树。严格模式下，读取用户表的查询无法使用镜像时会返回 SQLSTATE `55000`。允许回退的报表连接可设置 `prism.require_mirror = off` 和 `prism.enabled = on`。[会话模式与回退](query-routing.md)

按代价自动选路是试验性功能，默认关闭。演示使用严格模式，确保执行计划检查与 CDC 读取都走镜像。[试验性代价选路](query-routing.md#按代价选择执行路径试验性)

## 4. 验证更新同步

```sql
UPDATE prism_demo.orders SET amount = 25 WHERE id = 2;
SELECT pg_current_wal_insert_lsn() AS commit_lsn
\gset

SELECT prism.wait_until_applied(:'commit_lsn'::pg_lsn, 10000) AS caught_up;
```

`caught_up` 返回 `t` 后，将刚获取的 WAL 位置设为最低水位，读取更新后的合计。

```sql
SELECT set_config('prism.min_lsn', :'commit_lsn', false);
SELECT sum(amount) AS total FROM prism_demo.orders;
RESET prism.min_lsn;
RESET prism.require_mirror;
```

合计为 `65`。若等待返回 `f`，先检查镜像状态。应用接入时，在主库写连接提交后获取 WAL 位置，再将其传给同一数据库的报表连接。[提交后读取](query-routing.md#提交后读取)

## 5. 停止演示

### 临时集群

输入 `\q` 退出 `psql`，停止临时集群并删除第 1 步创建的目录。

```sh
"$pg_bin/pg_ctl" -D "$demo/data" -m fast -w stop &&
  rm -rf -- "$demo"
```

### 已有实例

如果使用已有实例，只需取消演示镜像登记并删除演示表和 schema。[镜像生命周期与运维](operations.md)

```sql
SELECT prism.drop_mirror('prism_demo.orders'::regclass);
DROP TABLE prism_demo.orders;
DROP SCHEMA prism_demo;
```
