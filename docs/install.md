# Install pg_prism

[中文](install.zh.md) · [Quick start](quickstart.md)

## Build and install

Use GNU Make, C and C++17 compilers, Git, `pkg-config`, and the LZ4 development files. Install the PostgreSQL 18 or 19 server development files and select that installation's `pg_config`.

```sh
export PG_CONFIG=/path/to/postgresql/bin/pg_config
make download-deps
make -j4
make install
```

You can also use `export PGXS=/path/to/pgxs.mk` in place of `PG_CONFIG`. Run `make install` with write access to the PostgreSQL installation.

`make download-deps` needs curl, gzip, and `shasum`. It can run without PostgreSQL or a compiler. It caches the pinned pg_duckdb and DuckDB sources, the DuckDB 2.0.1 shared library, and the signed Quack and httpfs files under `.prism-deps/`. The build verifies the inputs, applies the Prism patch and builds both PostgreSQL modules locally. Both modules load one DuckDB library from `$(pg_config --pkglibdir)/pg_prism/`. The extensions are installed in `$(pg_config --sharedir)/extension/pg_prism/`.

### Build offline

On a connected machine, create a dependency archive for the **target** platform. Use `osx_arm64` for macOS ARM, `linux_arm64` for Linux ARM, or `linux_amd64` for Linux x86-64. This example targets Linux x86-64.

```sh
make archive-deps DEPS_PLATFORM=linux_amd64
```

Copy the source checkout and the archive from `.prism-deps/` to the target with the build prerequisites installed. Unpack from the root of the target checkout.

```sh
mkdir -p .prism-deps/linux_amd64
tar -xzf /path/to/pg_prism-deps-linux_amd64.tar.gz -C .prism-deps/linux_amd64
export PG_CONFIG=/path/to/postgresql/bin/pg_config
make -j4
make install
```

The build and install steps use the local cache. To install on a host without a build toolchain, use a [matching binary archive](#build-and-install-a-ci-package).

### Use an existing DuckDB installation

Supply `DUCKDB_LIBDIR` and `DUCKDB_INCLUDEDIR` for a standalone PGXS build of pg_prism. Install the [patched pg_duckdb adapter](../patches/pg_duckdb-prism-executor.patch) at version 1.2.2 and use the same DuckDB 2.0.1 library for both modules. Set `DUCKDB_BUNDLE_DIR` to the directory containing the signed Quack and httpfs files for an offline standalone build. Use `prism.extension_directory` if the server should load those files from a separate directory.

## Enable in PostgreSQL

Add `pg_duckdb` and `pg_prism` to the server's `shared_preload_libraries` alongside the configured libraries, then restart PostgreSQL. Once both libraries are loaded, each database can be activated online. [Disposable cluster example](#start-a-temporary-cluster)

PostgreSQL 19's default `wal_level = replica` activates logical WAL when the first logical slot is created. `SHOW effective_wal_level` reports the active level. Each Prism worker allows its output plugin in its own session, so the instance's `output_plugin_libraries` can keep its default. [PostgreSQL 19 logical decoding](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html)

On PostgreSQL 18, set `wal_level = logical` in `postgresql.conf` on the primary and restart before registering mirrors. Verify it with `SHOW wal_level`. If you use physical standbys, the primary must generate logical WAL for their local Prism slots. PostgreSQL 18.7 also supports `output_plugin_libraries`. Prism configures its decoder in the worker session, so the instance can use the default allowlist. [PostgreSQL 18 WAL settings](https://www.postgresql.org/docs/18/runtime-config-wal.html) · [PostgreSQL 18 output plugin settings](https://www.postgresql.org/docs/18/runtime-config-replication.html#GUC-OUTPUT-PLUGIN-LIBRARIES)

### Start a temporary cluster

Run this example as a regular OS user. It starts PostgreSQL with a private Unix socket and opens `psql`.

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

When finished, exit `psql` with `\q` and stop the cluster with `"$pg_bin/pg_ctl" -D "$demo/data" -m fast -w stop`. The temporary cluster lives under `$demo`.

### Activate databases through SQL

Connect to each UTF-8 database as a superuser and register a source table.

```sql
CREATE EXTENSION pg_prism CASCADE;
SELECT prism.create_mirror('orders');
SELECT source, state, reason FROM prism.status;
```

The instance launcher starts a database worker after the first registration commits. Wait for `state = 'ready'` before requiring mirror reads. Databases activated later use the same SQL and their own worker, logical slot, and Quack listener. The launcher also discovers existing registrations at startup and on a hot standby as WAL is replayed. [Recovery and standby operations](operations.en.md#physical-hot-standby)

By default, each worker lets the operating system allocate a loopback TCP port when Quack binds. The worker publishes the actual endpoint in PostgreSQL shared memory for backends in its database and records the address in the server log. The endpoint can change when the worker restarts.

The mirror directory defaults to `<PGDATA>.pg_prism` alongside PGDATA, which keeps DuckDB files outside PostgreSQL base backups. The PostgreSQL service account needs write access to the directory or permission to create it in PGDATA's parent. For dedicated storage, set `prism.directory` to the absolute path of an existing writable directory outside PGDATA.

Allow one logical slot per database with active mirrors in `max_replication_slots`. In `max_worker_processes`, reserve one process per activated database plus one for the instance launcher, alongside other PostgreSQL workloads.

### Reporting roles

To enable routing for an existing reporting role, create a role for DuckDB access and grant membership along with normal PostgreSQL read privileges.

```sql
CREATE ROLE prism_analytics NOLOGIN;
GRANT prism_analytics TO report_reader;
GRANT SELECT ON orders TO report_reader;
```

Set `duckdb.postgres_role = 'prism_analytics'` in the PostgreSQL configuration and restart to apply it. For roles that need the WAL wait function, grant `USAGE` on schema `prism` and `EXECUTE` on `prism.wait_until_applied(pg_lsn, integer)`. See the [application guide](query-routing.en.md) for session behavior.

Experimental cost-based routing defaults to `off`. Enable it explicitly on the reporting session after enabling Prism routing. [Cost-based routing](query-routing.en.md#choose-a-path-by-estimated-cost-experimental)

## Build and install a CI package

The [package workflow](../.github/workflows/build-package.yml) builds PostgreSQL 18.7 and 19.0 from source on `macos-26`, `ubuntu-24.04`, and `ubuntu-24.04-arm`. It tests compatibility checks and rollback, then installs each archive into its build's PostgreSQL installation and exercises query routing, CDC, `EXPLAIN`, prepared statements, two-database activation, restart, and hot standby. Successful builds upload an archive and SHA-256 file as Actions artifacts.

Check the platform minimum in the archive's `BUILD-MANIFEST.txt`. The macOS arm64 CI build targets macOS 15.0 and runs tests on macOS 26. Linux packages built on Ubuntu 24.04 require glibc 2.38 or later, the system C++ runtime, and `liblz4.so.1`. Alpine/musl needs its own build. On Apple Silicon, the Linux amd64 DuckDB 2.0.1 binaries passed extension signature checks in OrbStack's QEMU backend. Rosetta rejected the same signed files. Use a native Linux amd64 runner or QEMU for this test. [OrbStack Rosetta setting](https://docs.orbstack.dev/settings#use-rosetta-to-run-intel-code)

Run the same pipeline locally from the repository root with the build dependencies installed. It needs a C++17 compiler, bison, flex, LZ4 and zlib development files, Git, curl, and Python 3. The build directory in this example is created by the script.

```sh
tools/build-package.sh 18.7 "$PWD/results/ci/local-pg18.7"
```

Choose the archive and its checksum file for your exact PostgreSQL patch release and architecture. Stop the target server before installing the package. On macOS, use `shasum -a 256 -c` for the checksum step. [GitHub Releases](https://github.com/yjhatfdu/pg_prism/releases)

```sh
archive=pg_prism-0.1.12-pg18.7-linux-amd64.tar.gz
sha256sum -c "$archive.sha256"
tar -xzf "$archive"
"./${archive%.tar.gz}/install.sh" /path/to/pg_config
```

Use an account with write access to both PostgreSQL install directories. The installer checks the PostgreSQL version, platform, runtime requirements, and payload hashes. If installation fails, the installer restores any files it replaced from temporary backups.

**Upgrading from 0.1.11 or earlier** requires the matching `pg_prism` and `pg_duckdb` from the same package. After restart, each node rebuilds its older mirrors once. Allow time for full scans and WAL catch-up. Check [mirror readiness](operations.en.md#durable-slots-and-wal-retention) before requiring mirror queries. The SQL extension version remains `0.1.8`.

Both PostgreSQL modules load one DuckDB 2.0.1 library from `$(pg_config --pkglibdir)/pg_prism/` by a module-relative path. The installer leaves any DuckDB library in the parent directory alone. The macOS adapter links LZ4 statically, and Linux uses the operating system's LZ4 and C++ runtime. Quack and httpfs live under `$(pg_config --sharedir)/extension/pg_prism/`. The build verifies the hashes of the official platform-specific assets, and DuckDB verifies their signatures at load time.

Each archive contains `BUILD-MANIFEST.txt` with build versions, source commits, upstream asset hashes, and the minimum platform version. [Third-party notices](../THIRD_PARTY_NOTICES.md)
