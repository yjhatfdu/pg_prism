# pg_prism

为 PostgreSQL Heap 表提供异步维护的 DuckDB 列式镜像。PostgreSQL 继续负责事务和物理复制。

每个启用镜像的数据库在节点本地由一个 PostgreSQL background worker 持有共享 DuckDB 实例。Worker 从 Heap 全量构建镜像，并从本地 WAL 解码已提交的变更，通过本地 DuckDB 连接异步批量写入。启用加速的 PG backend 通过 Quack 将合格的分析查询交给共享实例执行。默认查询与镜像不可用时的查询走 PostgreSQL。

项目处于预研阶段，实验基线为源码编译的 PostgreSQL 19.0、pg_duckdb v1.2.2 和 DuckDB v2.0.1。架构、已验证的路径和实现验收条件见 [预研记录](docs/mirror-upstream-notes.md)。
