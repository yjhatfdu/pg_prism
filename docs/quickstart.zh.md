# 快速开始

[English](quickstart.md) · [项目概览](../README.zh.md)

pg_prism 适合对 PostgreSQL 业务表做扫描、关联和聚合的报表或仪表盘。写入仍由 PostgreSQL 处理，提交后的变更异步同步到 DuckDB 镜像。报表继续使用 PostgreSQL 连接和原来的 SQL。

## 为表创建镜像

先在 PostgreSQL 中预加载两个模块。PostgreSQL 18 还需设置 `wal_level = logical`。以超级用户连接源表所在的数据库。示例使用已有的普通 Heap 表 `public.orders`，它有主键和数值列 `amount`。[安装并启用 pg_prism](install.zh.md#启用-postgresql)

```sql
CREATE EXTENSION IF NOT EXISTS pg_prism CASCADE;
SELECT prism.create_mirror('public.orders');

SELECT source, state, reason
FROM prism.status
WHERE source = 'public.orders'::regclass;
```

登记提交后开始构建初始快照。等 `state` 变为 `ready` 即可使用镜像。

## 让报表查询走镜像

在报表会话里启用路由，查询继续使用原表名。

```sql
SET prism.enabled = on;
SELECT sum(amount) AS total FROM public.orders;

EXPLAIN (ANALYZE, COSTS OFF)
SELECT sum(amount) FROM public.orders;
```

计划中的 `PrismMirrorScan` 和 DuckDB 算子树表明查询走了镜像。镜像不可用或查询不满足条件时，可回退到 PostgreSQL。需要强制查询走镜像时，设置 `prism.require_mirror = on`。

## 应用接入

- 在报表连接上启用路由。需要立即读到本事务写入的数据时，使用事务连接。
- 如果报表需要看到某次提交，把提交后的 WAL 位置传给报表连接，等待镜像同步到该位置。[提交后读取](query-routing.md#提交后读取)
- 通过 `prism.status` 查看各表是否就绪，通过 `prism.node_status` 查看 worker 状态。[镜像运维](operations.md)
