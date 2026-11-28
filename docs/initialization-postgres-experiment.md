# DuckDB Postgres Scanner 初始化实验

[English](initialization-postgres-experiment.en.md) · [镜像运维](operations.md#cdc-批次和源表-ddl)

2026-11-26，在 Apple M1 Max 上使用源码构建的 PostgreSQL 19.0、DuckDB 2.0.1 和官方 `postgres_scanner` 扩展 `8b9d0bbe8d`。两种路径在同一个 `pg_prism` 实验版本中运行，使用相同的 PG 逻辑槽、DuckDB 镜像结构、主键索引、两个 DuckDB 线程和现有 CDC。Scanner 通过 Unix socket 连接节点本地 PG，使用二进制 `COPY`，每个扫描任务覆盖 128 个 Heap 页。

## 快照与 CDC

1. pg_prism worker 保留原有逻辑槽初始化逻辑，取出配对的快照和一致点 LSN。Scanner 路径用 `ExportSnapshot(GetActiveSnapshot())` 导出这个快照，并保持导出事务打开。
2. 在同一 DuckDB 连接上，只读 `ATTACH` 本地 PG，配置 `REPEATABLE READ`。开启 DuckDB 事务后先通过 `postgres_execute(..., modifies_database=false)` 在远端执行 `SET TRANSACTION SNAPSHOT`，随后通过同一个 attach 执行 `INSERT INTO mirror SELECT …`。服务器日志确认了两个执行二进制 `COPY` 的 PG 连接，在各自第一次 `COPY` 前都已导入快照。第二个连接导入的是 Scanner 从第一个连接再次导出的同一可见性快照。
3. DuckDB 提交镜像后，原有 CDC 从配对的逻辑槽起点继续。测试等待 `applied_lsn` 和槽的 `confirmed_flush_lsn` 覆盖写入结束位置。

PostgreSQL 的逻辑解码保证配对快照之后的变更进入变更流。Scanner 在可并行的 `REPEATABLE READ` 扫描中会重新导出当前远端快照，供额外读连接导入。[PostgreSQL 19 逻辑解码](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html#LOGICALDECODING-EXPLANATION-EXPORTED-SNAPSHOTS) · [DuckDB 并行扫描与快照](https://duckdb.org/2022/09/30/postgres-scanner#transactional-synchronization)

复现命令使用源码安装的 PG 前缀，其中已安装 pg_duckdb 和 pg_prism。DuckDB 扩展目录中应有与 CLI 版本匹配的 Quack、HTTPFS 和 Postgres Scanner。脚本复制 PG 安装目录并在临时目录构建实验 worker。

```sh
"$DUCKDB_CLI" -c "SET extension_directory='$DUCKDB_EXTENSIONS'; INSTALL postgres;"
python3 test/initialization.py --pg-prefix "$PG19_PREFIX" \
  --duckdb "$DUCKDB_CLI" --duckdb-include "$DUCKDB_INCLUDE" \
  --extension-dir "$DUCKDB_EXTENSIONS" --rows 1000000 --trials 3
```

## 正确性验证

在 worker 取得快照后、扫描前提交一笔 INSERT、UPDATE、DELETE。扫描开始后执行 20 笔更新、删除、插入，并在每笔中通过 savepoint 回滚一条插入。另一事务在扫描前开始，扫描结束后才提交主键修改。两次校验均对按主键排序的全列 CSV 计算 SHA-256，分别比较 CDC 前的 DuckDB 基础镜像与写前 PG 数据、CDC 追平后的 DuckDB 镜像与最终 PG 数据。

主库上的 Heap 和 Scanner，以及物理热备上的 Scanner，均通过两次校验。三组在扫描窗口内各有 20 笔提交，同时保留原 worker 和逻辑槽。对照组省略 `SET TRANSACTION SNAPSHOT`，基础镜像校验失败，CDC 重放后最终校验仍通过。本例中的幂等合并掩盖了初始化不一致，因此需要在 CDC 前单独核对基础镜像。

## 初始化吞吐

主库每次初始 100 万行，单组 3 次，交替执行顺序。窄表为两列 `BIGINT`，Heap 为 42.2 MiB。混合表增加一列 `INTEGER` 和一列可空 `TEXT`，非空文本 96 字节，Heap 为 136.1 MiB。索引大小未计入 Heap 字节数。种表和校验读取使测试接近热缓存。并发组有一个连接在扫描期间完成 20 笔写入，另有一笔跨扫描提交的事务。

计时从配对快照已建立、测试闸门释放起，到 DuckDB 提交镜像并完成清理为止。Scanner 计入加载扩展、连接、导入快照和提交后的解除挂载。计时区间之外进行建槽、快照文件校验和 CDC 追平。全部 24 次吞吐试跑均通过基础镜像和追平后的完整数据校验。

| 数据与写入负载 | Heap + Appender 中位耗时 | DuckDB Scanner 中位耗时 | Heap 百万行/秒 | Scanner 百万行/秒 |
| --- | ---: | ---: | ---: | ---: |
| 窄表，无并发 | 252 ms | 435 ms | 3.97 | 2.30 |
| 窄表，有并发 | 253 ms | 440 ms | 3.96 | 2.27 |
| 混合表，无并发 | 839 ms | 782 ms | 1.19 | 1.28 |
| 混合表，有并发 | 804 ms | 820 ms | 1.24 | 1.22 |

窄表两组的 Scanner 吞吐约为 Heap 的 57–58%。混合表两条路径的样本范围重叠，有并发时分别为 781–821 ms 和 807–937 ms。当前结果支持继续以本地 Heap 扫描为默认路径。Scanner 仍用于可复现实验，尚未进行冷缓存、更多扫描线程、并发 DDL 或大体量 TOAST 数据测试。
