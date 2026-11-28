# Application integration and query routing

[中文](query-routing.md) · [Quick start](quickstart.md)

Applications use the PostgreSQL protocol, regular SQL, driver parameters, and existing table privileges. Prism picks the DuckDB instance and Quack listener for the database of the PostgreSQL connection. Applications keep their PostgreSQL host and port. [SQL activation and reporting roles](install.md#activate-databases-through-sql)

## Choose a read mode

| Connection setting | Intended use | Query behavior |
| --- | --- | --- |
| `prism.enabled` and `prism.require_mirror` both `off` (default) | Transactional queries | Use PostgreSQL execution. |
| `SET prism.enabled = on` | Analytics that can tolerate asynchronous data and PostgreSQL fallback | Eligible queries use mirrors. Stale or unavailable mirrors and unsupported SQL use PostgreSQL execution. |
| Also set `prism.cost_based_routing = on` | An experiment on a connection mixing point lookups and analytics | PostgreSQL compares estimated native and mirror costs. This setting defaults to `off`. |
| `SET prism.require_mirror = on` | Reports that must run on mirrors | This switch enables routing on its own. A top-level `SELECT` reading user tables returns SQLSTATE `55000` if it cannot use mirrors. |

Routing applies to standalone, read-only `SELECT` statements in autocommit. Transaction blocks, locking reads, and statements using a transaction-level snapshot retain PostgreSQL transaction semantics. In required mode, such reads of user tables are rejected. Table-free expressions, catalog reads, and `prism` administration queries remain available. Writes go through PostgreSQL.

Use separate connections for reporting and transactional work. Session settings, prepared statements, and the minimum WAL position are scoped to the physical connection. Set the mode at connection initialization or give the reporting login a per-database default such as `ALTER ROLE report_user IN DATABASE postgres SET prism.enabled = on;`. Before returning a connection to the pool, clear any request-specific `prism.min_lsn` and restore its routing settings. `SET LOCAL` inside a transaction follows the same transaction read rules.

### Choose a path by estimated cost (experimental)

```sql
SET prism.enabled = on;
SET prism.cost_based_routing = on;
EXPLAIN SELECT sum(amount) FROM orders;
```

Automatic routing requires `prism.enabled = on`. `prism.require_mirror = on` takes precedence over cost comparison. Use `RESET prism.cost_based_routing` to restore the inherited setting or explicitly set it to `off` to prefer mirrors again. The model is calibrated using benchmark measurements, and route selection can vary with data volume, distribution, and hardware.

Prism adds a mirror candidate when PostgreSQL chooses the final path for base tables and relations flattened into the same query level. For derived aggregates, CTEs, and queries with subplans, Prism obtains the complete native plan and compares its cost with a whole-query mirror estimate. A winning mirror reuses the same SQL conversion, result handling, and native fallback as required mirror mode. PostgreSQL still handles top-level windows and set operations in automatic mode.

The cost model estimates logical scan bytes for columns used in projections, filters, and joins. It also accounts for 2,048-row vectors, operator work, and the count and width of rows sent to PostgreSQL. Whole-query estimates count each table occurrence and use PostgreSQL plan row counts to approximate aggregation and join work. DuckDB can decorrelate subqueries, so the estimate counts each subplan once. The model prices bounded Top-N by the retained rows and accounts for string matching and cross-table membership tests. The model charges a full scan of the referenced columns. DuckDB can use compression and row group pruning during execution. [DuckDB vectors](https://duckdb.org/docs/2.0/internals/vector) · [Subquery decorrelation](https://duckdb.org/2023/05/26/correlated-subqueries-in-sql#performance) · [DuckDB row group pruning](https://duckdb.org/docs/2.0/guides/performance/indexing#zonemaps)

The conversion defaults to `prism.cost_pg_units_per_ms = 1000`. A new backend uses `prism.cost_cold_startup_ms = 70`. After its first mirror access, it uses `prism.cost_warm_startup_ms = 4`. These defaults come from the single-table benchmarks and can be adjusted for the deployment. The model adds a 15% margin to mirror costs. For a chosen mirror path, `EXPLAIN` shows the estimate method (`Upper paths` or `Whole query`), projected logical bytes, estimated mirror duration, and native total cost. [Automatic routing results](benchmarks/auto-routing.en.md) · [PostgreSQL cost units](https://www.postgresql.org/docs/19/runtime-config-query.html#RUNTIME-CONFIG-QUERY-CONSTANTS)

When an uncorrelated scalar `InitPlan` repeatedly fetches heap tuples through a parameterized index scan, Prism multiplies the estimated nested loop outer rows by the estimated inner scan rows. It totals this work across the main plan and matching `InitPlan` nodes. `Index Only Scan` and `Memoize` inputs are excluded. The session setting `prism.cost_pg_index_heap_tuple_us` defaults to `0.35` microseconds per tuple. Set it to `0` to disable this calibration. Prism converts the estimated heap access time to PG cost units and compares using the greater of this value and the native total cost. For a winning mirror, `EXPLAIN` also shows `Native comparison cost` and `Estimated repeated heap tuples`. [TPC-H Q11 measurements](benchmarks/auto-routing.en.md#initplan-cost-calibration-for-q11)

Estimation runs locally. Regular planning and cost comparisons need no Quack `EXPLAIN`. PostgreSQL caches prepared-statement plans, and custom plans can choose a path using the bound values. The first mirror access and changes to session cost settings invalidate cached decisions. An explicit `EXPLAIN` can still show the DuckDB operator tree. [Cost routing regression](../test/cost_routing.py)

### Bind driver parameters

Use the driver's parameter binding API. SQL `PREPARE/EXECUTE`, the extended query protocol, and PostgreSQL generic and custom plans share the same path. Prism converts the bound values at each execution. Tested parameter types include Boolean, integer, `numeric`, `text`, `varchar`, and UUID. The bound expressions must satisfy the pushdown rules.

```sql
SET prism.require_mirror = on;
PREPARE order_total(bigint) AS
    SELECT count(*), sum(amount) FROM orders WHERE id >= $1;
EXECUTE order_total(10);
EXECUTE order_total(20);
```

### Inspect the DuckDB operator tree

`EXPLAIN` shows a `DuckDB Plan` under `PrismMirrorScan` for a mirror query. In text output, arrows and indentation show parent and child operators. `EXPLAIN (FORMAT JSON)` emits an object for each operator and puts children in its `Plans` array. Details include the operator name, filters, scan target, and estimated row count.

```sql
EXPLAIN (VERBOSE) SELECT sum(amount) FROM orders WHERE id >= 10;
EXPLAIN (ANALYZE, FORMAT JSON) SELECT sum(amount) FROM orders WHERE id >= 10;
```

Plain `EXPLAIN` retrieves the physical plan. `EXPLAIN ANALYZE` uses a zero-row query to validate remote binding and result types, then runs the remote query once to obtain operator row counts and timing. Result rows stay in DuckDB. For queries DuckDB resolves during planning, such as some `COUNT(*)` queries, Prism also fetches the physical plan. With `SERIALIZE` or result expressions requiring PostgreSQL `numeric` computation, PostgreSQL consumes and processes the rows and the DuckDB subtree shows estimates. Fetching estimates only plans the SQL. If remote profiling returns no usable result, Prism reports an error to avoid resending a query that may already have run. [DuckDB profiling](https://duckdb.org/docs/2.0/dev/profiling)

Parameterized plans omit `Mirror SQL`. Operator filters may include bound values. When a mirror candidate falls back, the plan shows `Mirror fallback`. Queries ruled out at planning time show the native plan. [EXPLAIN regression](../test/explain.py)

### Read after commit

`prism.max_lag_bytes` bounds the byte gap between the node's WAL boundary and the mirror watermark for the current database. The default is `-1`. The primary uses its flush position, and a hot standby uses its replay position. WAL generated by other transactions on the instance can contribute to this gap. To see a particular committed write in the mirror, use write and reporting connections to the same logical database.

1. Once the writer commits, run `SELECT pg_current_wal_insert_lsn();` on the primary. This position covers the previous commit and can include concurrent writes.
2. On the reporting connection, call `SELECT prism.wait_until_applied($1::pg_lsn, $2::integer);` with that position and a timeout in milliseconds. A result of `true` means CDC on the current node and database has reached it. A timeout, pause, or unavailable worker returns `false`. Passing `0` checks the current position immediately.
3. On the same reporting connection, run `SELECT set_config('prism.min_lsn', $1::text, false);` with the required position and run the report. With `prism.require_mirror` enabled, execution rechecks the position and all participating mirrors. If a needed mirror rebuilds or becomes unavailable after the wait, the read fails. Clear `prism.min_lsn` when the report is finished.

Applications that fall back on timeout can run a transactionally consistent PostgreSQL read on the primary. For fallback on a standby, also confirm that PostgreSQL on that standby has replayed the required position. The position applies to the matching WAL history of the source database. Obtain a new position after switching to another timeline or cluster.

### Execution failures and permissions

Ordinary roles need `SELECT` on the source PostgreSQL tables or columns and membership in the role set by `duckdb.postgres_role`. PostgreSQL evaluates row-level security policies for RLS tables. To call `prism.wait_until_applied()`, a role also needs `USAGE` on schema `prism` and `EXECUTE` on the function.

In preferred mode, Prism can use the native plan if the mirror is unavailable or remote execution fails before the first result row. In required mode, these failures return `55000`. If remote execution fails after partial results, Prism reports `08006` in either mode. Integer division errors retain their PostgreSQL SQLSTATE in either mode. Base retries on the report's idempotency and freshness requirements.

## pg_duckdb integration

Prism checks the bound query tree, the availability of every table's mirror, and known cross-engine semantic differences. Read-only candidates reuse pg_duckdb statement checks and `pgduckdb_get_querydef()`. The shared deparser handles compatible PostgreSQL built-in functions, arithmetic, aggregates, and window expressions, then DuckDB binds the generated SQL. A binding failure or incompatible return type causes fallback or an error according to the read mode. User-defined functions and functions depending on PostgreSQL session state run in PostgreSQL.

The adapter renders base relations as `prism_mirror.r_<oid>`. CTEs, subqueries, and aliases follow upstream scoping rules. The native plan retains source table and column permissions, dependencies, and a fallback path. At execution, Prism checks the schema, file identity, build state, and WAL position of all participating mirrors.

The adapter also reuses `DuckDBManager` connection management, `ExecuteQuery`, batch reads, cancellation, and conversion from DuckDB values to PostgreSQL Datums. Prism sends signed read-only queries via Quack to the resident worker. For an integer or `numeric` average returned directly in the outermost projection, DuckDB computes the exact `SUM` and `COUNT` and the PostgreSQL backend applies native `numeric` division to restore the result and scale. When sorted by such an average, DuckDB uses a numeric sort key rounded by PostgreSQL rules. PostgreSQL also performs `numeric / numeric` when returned directly and unused for sorting or deduplication. Plan and `EXPLAIN` output omit Quack credentials. [PostgreSQL aggregate types](https://www.postgresql.org/docs/19/functions-aggregate.html)

Integer `/` runs as DuckDB `//` at the result width selected by PostgreSQL, whether `smallint`, `integer`, or `bigint`. Quotients truncate toward zero. Division by zero and overflow report PostgreSQL SQLSTATEs `22012` and `22003`, respectively.

`AVG` used for sorting or comparison can run in the mirror for integer expressions and `numeric` columns with known precision and scale. Comparisons support averages and their addition, subtraction, and multiplication expressions in `HAVING` and scalar subqueries. DuckDB computes `SUM(x)` and the non-null `COUNT(x)`, then uses Prism's exact division function. The function chooses the scale using PostgreSQL 19 rules and rounds ties away from zero. If the sum exceeds `DECIMAL(38,s)` or the computed average cannot be stored exactly in `DECIMAL(38,24)`, mirror failure handling applies. [Mirror average implementation](../src/prism_numeric.c)

Supported date and time units for `EXTRACT` preserve PostgreSQL's numeric type and BC year values. Compatible three-argument `regexp_replace` uses the corresponding DuckDB function while preserving PostgreSQL's default newline matching. Expressions involving regex alternative ordering, engine-specific escapes, or locale can fall back depending on their semantics. [PostgreSQL pattern matching](https://www.postgresql.org/docs/19/functions-matching.html) · [DuckDB regular expressions](https://duckdb.org/docs/2.0/sql/functions/regular_expressions)

Supported aggregates accept `FILTER (WHERE ...)` if the predicate passes expression validation. Each aggregate keeps its own predicate. For a split `AVG(x) FILTER (WHERE p)`, both `SUM(x)` and `COUNT(x)` use the same `FILTER (WHERE p)`. Check `Mirror SQL` in `EXPLAIN (VERBOSE)` for literal queries. [DuckDB aggregate filters](https://duckdb.org/docs/current/sql/query_syntax/filter)

A change to a read mode switch invalidates cached PostgreSQL plans. Eligible parameterized queries retain the validated query tree. At execution, Prism substitutes typed constants and generates mirror SQL through the same upstream deparser. It rechecks mirror availability, permissions, and session state for existing plans. [Prism adapter patch](../patches/pg_duckdb-prism-executor.patch)

## Result checks on PostgreSQL 19.0

The routing check runs PostgreSQL, `duckdb.force_execution`, and `prism.enabled` queries on the same data and compares the results. `EXPLAIN ANALYZE` verifies actual execution through pg_duckdb's `DuckDBScan` and Prism's mirror scan. `VERBOSE` shows the remote SQL. The checks also cover output metadata, cached plans, role permissions, and fallback when WAL lag exceeds the limit. [Routing regression](../test/routing.py)

| Query shape | Verified Prism behavior |
| --- | --- |
| Column projections, integer comparisons, text equality with deterministic collation, `IS NULL` | Shared DuckDB executes |
| Integer ordering, `NULLS FIRST/LAST`, constant `LIMIT/OFFSET` | Shared DuckDB executes |
| `COUNT`, integer `COUNT(DISTINCT)`, integer `SUM/MIN/MAX`, integer grouping, supported `HAVING`, aggregate `FILTER` | Shared DuckDB executes |
| `INNER JOIN` and `LEFT JOIN` with all input tables mirrored | Shared DuckDB executes |
| Read-only non-recursive CTEs including `MATERIALIZED`, `FROM` subqueries, `row_number()`, integer `+`, `-`, and `*` | Shared DuckDB executes |
| `CASE`, `COALESCE`, `NULLIF`, `LIKE`, date comparisons, `EXTRACT(YEAR …)`, `EXTRACT(MINUTE …)`, `date_trunc('minute', …)`, `length`, `reverse`, and compatible regular expression replacement | Shared DuckDB executes |
| `EXISTS`, scalar subqueries, `IN (SELECT …)`, `IN` lists, `VALUES`, and set operations | Verified read-only forms run on the shared DuckDB |
| Representable exact numeric addition, subtraction, multiplication, and `SUM`, plus directly returned integer or `numeric` averages and `numeric` division | Shared DuckDB scans and aggregates, and PostgreSQL completes exact division where needed |
| Fixed-precision `AVG(numeric)` in comparisons, including scalar subqueries | Shared DuckDB performs `SUM/COUNT`, exact division, and comparison |
| These query shapes with bound quotes in strings, integers, exactly representable decimals, and NULLs | Shared DuckDB executes |
| A mix of mirrored and unmirrored tables, including in nested CTEs | Fallback |
| Integer `/`, user-defined functions, write CTEs, and colliding identifiers that differ only by case | Fallback |

Mirror selection depends on the mode, query shape, and runtime state. The application regression covers parameter binding, generic and custom plans, WAL waits, unavailability fallback, and required mode. [Application regression](../test/application.py)

All 22 original TPC-H SF 0.01 queries used the mirrors in required mode and matched PostgreSQL row by row. The tests cover exact average pushdown for Q17 and Q22, a non-null Q17 result after records arrive through CDC, remote SQL for aggregate `FILTER`, and average rounding and overflow boundaries. [Small TPC-H regression](../test/tpch.py)

On ClickBench's first million-row shard, all 43 original statements used mirrors. Unmodified Q27, Q28, and Q42 results matched PostgreSQL. The original Q18 orders only by count. Adding a tie-breaker produced matching results. This check compared routing and results. [ClickBench benchmark](benchmarks/clickbench.en.md)
