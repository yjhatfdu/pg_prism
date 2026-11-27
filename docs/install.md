# Install pg_prism

## Prerequisites

You need PostgreSQL 19 with the server development headers, GNU Make, a C compiler, and the DuckDB 2.0.1 C headers and shared library. Use the `pg_config` belonging to the target PostgreSQL instance. The latest install and regression checks used a source-built PostgreSQL 19.0 on macOS arm64.

Install pg_duckdb 1.2.2 against the same PostgreSQL and DuckDB shared library. Transparent query routing and automatic loading of the packaged Quack client use the [Prism adapter patch](../patches/pg_duckdb-prism-executor.patch). The adapter is tested against commit `4e921ffbe4a16b3caec6cf24ca0151fa9d88032d`. [PostgreSQL PGXS documentation](https://www.postgresql.org/docs/19/extend-pgxs.html) · [DuckDB release assets](https://github.com/duckdb/duckdb/releases/expanded_assets/v2.0.1)

### Build pg_duckdb with the adapter

Set `PG_CONFIG` to the target PostgreSQL and `DUCKDB_LIBDIR` to the directory holding the DuckDB release shared library. Release archives may place the library and C headers in the same directory.

```sh
git clone --depth 1 --branch v1.2.2 --recurse-submodules --shallow-submodules \
  https://github.com/duckdb/pg_duckdb.git
git -C pg_duckdb apply /path/to/pg_prism/patches/pg_duckdb-prism-executor.patch
```

Use pg_duckdb's PGXS Makefile to build and install the patched module. For builds that use the released shared library, the following flags select that library while retaining upstream's pinned headers. The C++ compiler and LZ4 development package are also required.

```sh
case "$(uname -s)" in
  Darwin) shared_lib=libduckdb.dylib; cxx_runtime=-lc++ ;;
  Linux)  shared_lib=libduckdb.so; cxx_runtime=-lstdc++ ;;
esac

pg_libdir=$("$PG_CONFIG" --pkglibdir)
build_lib="$PWD/pg_duckdb/third_party/duckdb/build/release/src"
mkdir -p "$build_lib"
cp "$DUCKDB_LIBDIR/$shared_lib" "$build_lib/$shared_lib"
flags="-Wl,-rpath,$pg_libdir -L$build_lib -lduckdb $cxx_runtime $(pkg-config --libs liblz4)"

make -C pg_duckdb PG_CONFIG="$PG_CONFIG" FULL_DUCKDB_LIB="$build_lib/$shared_lib" PG_DUCKDB_LINK_FLAGS="$flags"
make -C pg_duckdb PG_CONFIG="$PG_CONFIG" FULL_DUCKDB_LIB="$build_lib/$shared_lib" PG_DUCKDB_LINK_FLAGS="$flags" install
```

## Build and install pg_prism

Run PGXS in the pg_prism source tree. `DUCKDB_INCLUDEDIR` defaults to the include directory reported by `pg_config`. `DUCKDB_LIBDIR` defaults to the PostgreSQL module directory, where the pg_duckdb install places its shared DuckDB library.

```sh
export PG_CONFIG=/path/to/postgresql/bin/pg_config
export DUCKDB_INCLUDEDIR=/path/to/duckdb/include

make
make install
```

The default build uses curl and gzip to stage signed DuckDB 2.0.1 builds of Quack and httpfs from the DuckDB extension repository. The cache is local to the checkout. On a platform that reports a different DuckDB platform identifier, set `DUCKDB_PLATFORM` to the value of DuckDB's `PRAGMA platform;`. For offline packaging, set `DUCKDB_BUNDLE_DIR` to an existing directory that contains both `quack.duckdb_extension` and `httpfs.duckdb_extension` for the target version and architecture.

```sh
make DUCKDB_BUNDLE_DIR=/path/to/signed-extensions
make DUCKDB_BUNDLE_DIR=/path/to/signed-extensions DESTDIR=/path/to/package-root install
```

The installed files go under `$(pg_config --sharedir)/extension/pg_prism/`. This is the default `prism.extension_directory`. pg_prism and the patched pg_duckdb load the signed files by path. PostgreSQL startup and Prism queries can use these files offline.

If you already manage a separate DuckDB extension directory, set `prism.extension_directory` explicitly. A flat override containing both files uses the same loading path as the default bundle. For an existing versioned DuckDB extension cache, also set `duckdb.extension_directory` and register the installed plugins using the repository from which they were installed.

## Enable in PostgreSQL

Follow the [README quickstart](../README.md#quickstart) to preload `pg_duckdb` and `pg_prism` at server startup. This is an instance-level step. Once both libraries are loaded, databases can be activated online.

PostgreSQL 19's default `wal_level = replica` activates logical WAL when the first logical slot is created. `SHOW effective_wal_level` reports the active level. Each Prism worker allows its output plugin in its own session, so the instance's `output_plugin_libraries` can keep its default. [PostgreSQL 19 logical decoding](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html)

### Activate databases through SQL

Leave `prism.database` and `prism.databases` unset for automatic activation. Connect to each UTF-8 database as a superuser and register a source table.

```sql
CREATE EXTENSION pg_prism CASCADE;
SELECT prism.create_mirror('orders');
SELECT source, state, reason FROM prism.status;
```

The instance launcher starts a database worker after the first registration commits. Wait for `state = 'ready'` before requiring mirror reads. Databases activated later use the same SQL and their own worker, logical slot, and Quack listener. The launcher also discovers existing registrations at startup and on a hot standby as WAL is replayed. [Recovery and standby operations](operations.md#物理热备)

By default, each worker lets the operating system allocate a loopback TCP port when Quack binds. The worker publishes the actual endpoint in PostgreSQL shared memory for backends in its database and records the address in the server log. The endpoint can change when the worker restarts.

The mirror directory defaults to `<PGDATA>.pg_prism` alongside PGDATA, which keeps DuckDB files outside PostgreSQL base backups. The PostgreSQL service account needs write access to the directory or permission to create it in PGDATA's parent. For dedicated storage or existing mirrors, set `prism.directory` to the absolute path of an existing writable directory outside PGDATA.

Allow one logical slot per database with active mirrors in `max_replication_slots`. In `max_worker_processes`, reserve one process per activated database plus one for the instance launcher, alongside other PostgreSQL workloads.

### Optional fixed database list

Existing deployments can use either `prism.database` for one database or `prism.databases` for an ordered comma-separated list. Double-quote names containing spaces or commas in the list. The default `prism.quack_port = 0` gives each worker an automatically allocated port. A nonzero value assigns consecutive ports in list order. Reserve distinct ports for each instance sharing a host when using this option. Changes to the list or port take effect at PostgreSQL startup.

### Reporting roles

To enable routing for an existing reporting role, create a role for DuckDB access and grant membership along with normal PostgreSQL read privileges.

```sql
CREATE ROLE prism_analytics NOLOGIN;
GRANT prism_analytics TO report_reader;
GRANT SELECT ON orders TO report_reader;
```

Set `duckdb.postgres_role = 'prism_analytics'` in the PostgreSQL configuration. For roles that need the WAL wait function, grant `USAGE` on schema `prism` and `EXECUTE` on `prism.wait_until_applied(pg_lsn, integer)`. See the [application guide](query-routing.md) for session behavior.

## Upgrade an existing instance

Stop PostgreSQL to install the updated pg_prism binary, matching pg_duckdb adapter, and bundled extensions. Update physical replicas as well. To move from fixed mode to SQL activation, remove `prism.database` and `prism.databases` during this deployment. Keep the existing `prism.directory` on each node to reuse compatible mirror files and slots.

Rebuild pg_duckdb with the current adapter patch when upgrading to the extended expression routing. The matching adapter is needed for exact numeric casts and result conversion.

After starting PostgreSQL with the updated binaries, run the extension upgrade in each writable database that has an older version.

```sql
ALTER EXTENSION pg_prism UPDATE TO '0.1.8';
```

The upgrade keeps existing mirror registrations and records them for automatic discovery. Physical replicas replay the SQL upgrade and activation metadata from the primary. Local mirrors built in a format earlier than 0.1.5 are rebuilt once.

Check `pg_available_extensions` to verify that PostgreSQL sees the installed files. If a mirror does not become ready, inspect `prism.node_status` and the PostgreSQL logs. [Mirror operations](operations.md)
