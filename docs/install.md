# Install pg_prism

[中文](install.zh.md) · [Quick start](quickstart.md)

## Prerequisites

For a PGXS source build, use PostgreSQL 18 or 19 with the server development headers, GNU Make, a C compiler, and the DuckDB 2.0.1 C headers and shared library. Use the `pg_config` belonging to the target PostgreSQL instance. The [CI packages](#build-and-install-a-ci-package) target source-built PostgreSQL 18.7 and 19.0.

Install pg_duckdb 1.2.2 against the same PostgreSQL and DuckDB shared library. Transparent query routing and automatic loading of the packaged Quack client use the [Prism adapter patch](../patches/pg_duckdb-prism-executor.patch). The adapter is tested against commit `4e921ffbe4a16b3caec6cf24ca0151fa9d88032d`. [PostgreSQL PGXS documentation](https://www.postgresql.org/docs/19/extend-pgxs.html)

### Platforms and DuckDB assets

Build in a native environment for the target PostgreSQL architecture. Download and verify the matching archive, which provides the shared library and C headers. The Makefile uses the platform identifier to fetch Quack and httpfs. [DuckDB 2.0.1 downloads and checksums](https://github.com/duckdb/duckdb/releases/expanded_assets/v2.0.1) · [DuckDB extension distribution](https://duckdb.org/docs/2.0/extensions/extension_distribution)

| Target | DuckDB platform | Shared library archive | CI acceptance host |
| --- | --- | --- | --- |
| Darwin aarch64 (`arm64`) | `osx_arm64` | `duckdb-shared-libs-osx-arm64.tar.gz` | macOS 26 arm64 |
| Linux amd64 (`x86_64`, glibc) | `linux_amd64` | `duckdb-shared-libs-linux-amd64.tar.gz` | Ubuntu 24.04 x86-64 |
| Linux aarch64 (`arm64`, glibc) | `linux_arm64` | `duckdb-shared-libs-linux-arm64.tar.gz` | Ubuntu 24.04 arm64 |

Use the platform minimum in each package's `BUILD-MANIFEST.txt` for installation. CI targets macOS 15.0 at link time and runs acceptance on macOS 26. The Linux modules built on Ubuntu 24.04 require glibc 2.38 or later and the host's C++ runtime and `liblz4.so.1`. On Ubuntu, install `libstdc++6` and `liblz4-1` if needed. Alpine/musl and older glibc distributions need separate builds and acceptance.

On Apple Silicon, DuckDB 2.0.1's official Linux amd64 CLI rejected valid Quack and httpfs signatures under OrbStack's Rosetta backend. The same binaries and files loaded with signature checking enabled on OrbStack's fallback backend. The GitHub workflow uses a native x86-64 runner for Linux amd64. [OrbStack Rosetta setting](https://docs.orbstack.dev/settings#use-rosetta-to-run-intel-code)

### Build pg_duckdb with the adapter

Run the build from a writable directory. Set the paths below to your PostgreSQL installation, extracted DuckDB 2.0.1 release, and pg_prism checkout. If the DuckDB release archive puts the library and C headers together, use that directory for both DuckDB paths.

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

Use pg_duckdb's PGXS Makefile to build and install the patched module. The following flags select the release shared library and use the headers from the pinned submodule. This build also needs a C++17 compiler, `pkg-config` and the LZ4 development package.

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

## Build and install pg_prism

Use the same `PG_CONFIG` and DuckDB C headers. Link against the shared DuckDB library that the pg_duckdb install placed in PostgreSQL's module directory.

```sh
make -C "$prism_src" DUCKDB_LIBDIR="$pg_libdir"
make -C "$prism_src" DUCKDB_LIBDIR="$pg_libdir" install
```

The default build uses curl and gzip to stage signed DuckDB 2.0.1 builds of Quack and httpfs from the DuckDB extension repository. The cache is local to the checkout. On a platform that reports a different DuckDB platform identifier, set `DUCKDB_PLATFORM` to the value of DuckDB's `PRAGMA platform;`. For offline packaging, set `DUCKDB_BUNDLE_DIR` to an existing directory that contains both `quack.duckdb_extension` and `httpfs.duckdb_extension` for the target version and architecture.

```sh
make -C "$prism_src" DUCKDB_LIBDIR="$pg_libdir" DUCKDB_BUNDLE_DIR=/path/to/signed-extensions
make -C "$prism_src" DUCKDB_LIBDIR="$pg_libdir" DUCKDB_BUNDLE_DIR=/path/to/signed-extensions DESTDIR=/path/to/package-root install
```

The installed files go under `$(pg_config --sharedir)/extension/pg_prism/`. This is the default `prism.extension_directory`. pg_prism and the patched pg_duckdb load the signed files by path. PostgreSQL startup and Prism queries can use these files offline.

With the installation above, both modules find the shared DuckDB library next to themselves through `@loader_path` on Darwin and `$ORIGIN` on Linux. Install the library once in `$(pg_config --pkglibdir)`. Use the library and extension files from the same DuckDB release and platform across the deployment. If an instance already uses an incompatible DuckDB library, use a dedicated PostgreSQL installation for this bundle.

If you already manage a separate DuckDB extension directory, set `prism.extension_directory` explicitly. A flat override containing both files uses the same loading path as the default bundle. For an existing versioned DuckDB extension cache, also set `duckdb.extension_directory` and register the installed plugins using the repository from which they were installed.

## Enable in PostgreSQL

Add `pg_duckdb` and `pg_prism` to the server's `shared_preload_libraries` alongside the configured libraries, then restart PostgreSQL. Once both libraries are loaded, each database can be activated online. [Disposable cluster example](quickstart.md#1-install-and-start-postgresql)

PostgreSQL 19's default `wal_level = replica` activates logical WAL when the first logical slot is created. `SHOW effective_wal_level` reports the active level. Each Prism worker allows its output plugin in its own session, so the instance's `output_plugin_libraries` can keep its default. [PostgreSQL 19 logical decoding](https://www.postgresql.org/docs/19/logicaldecoding-explanation.html)

On PostgreSQL 18, set `wal_level = logical` in `postgresql.conf` on the primary and restart before registering mirrors. Verify it with `SHOW wal_level`. If you use physical standbys, the primary must generate logical WAL for their local Prism slots. PostgreSQL 18.7 also supports `output_plugin_libraries`. Prism configures its decoder in the worker session, so the instance can use the default allowlist. [PostgreSQL 18 WAL settings](https://www.postgresql.org/docs/18/runtime-config-wal.html) · [PostgreSQL 18 output plugin settings](https://www.postgresql.org/docs/18/runtime-config-replication.html#GUC-OUTPUT-PLUGIN-LIBRARIES)

### Activate databases through SQL

Leave `prism.database` and `prism.databases` unset for automatic activation. Connect to each UTF-8 database as a superuser and register a source table.

```sql
CREATE EXTENSION pg_prism CASCADE;
SELECT prism.create_mirror('orders');
SELECT source, state, reason FROM prism.status;
```

The instance launcher starts a database worker after the first registration commits. Wait for `state = 'ready'` before requiring mirror reads. Databases activated later use the same SQL and their own worker, logical slot, and Quack listener. The launcher also discovers existing registrations at startup and on a hot standby as WAL is replayed. [Recovery and standby operations](operations.en.md#physical-hot-standby)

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

Set `duckdb.postgres_role = 'prism_analytics'` in the PostgreSQL configuration and restart to apply it. For roles that need the WAL wait function, grant `USAGE` on schema `prism` and `EXECUTE` on `prism.wait_until_applied(pg_lsn, integer)`. See the [application guide](query-routing.en.md) for session behavior.

Experimental cost-based routing defaults to `off`. Enable it explicitly on the reporting session after enabling Prism routing. [Cost-based routing](query-routing.en.md#choose-a-path-by-estimated-cost-experimental)

## Upgrade an existing instance

Stop PostgreSQL to install the updated pg_prism binary, matching pg_duckdb adapter, and bundled extensions. Update physical replicas as well. To move from fixed mode to SQL activation, remove `prism.database` and `prism.databases` during this deployment. Keep the existing `prism.directory` on each node to reuse compatible mirror files and slots.

Rebuild pg_duckdb with the current adapter patch when upgrading to the extended expression routing. The matching adapter is needed for exact numeric casts and result conversion.

The binary release version is recorded in the archive name and build manifest. A database already at SQL extension version `0.1.8` only needs the binary replacement and PostgreSQL restart. After starting PostgreSQL with the updated binaries, run the extension upgrade in each writable database at a SQL version earlier than `0.1.8`.

```sql
ALTER EXTENSION pg_prism UPDATE TO '0.1.8';
```

The upgrade keeps existing mirror registrations and records them for automatic discovery. Physical replicas replay the SQL upgrade and activation metadata from the primary. Local mirrors built in a format earlier than 0.1.5 are rebuilt once.

Check `pg_available_extensions` to verify that PostgreSQL sees the installed files. If a mirror does not become ready, inspect `prism.node_status` and the PostgreSQL logs. [Mirror operations](operations.en.md)

## Build and install a CI package

The [package workflow](../.github/workflows/build-package.yml) builds PostgreSQL 18.7 and 19.0 from source on `macos-26`, `ubuntu-24.04`, and `ubuntu-24.04-arm`. It tests compatibility checks and rollback, then installs each archive into its build's PostgreSQL installation and exercises query routing, CDC, `EXPLAIN`, prepared statements, two-database activation, restart, and hot standby. Successful builds upload an archive and SHA-256 file as Actions artifacts.

Run the same pipeline locally from the repository root with the build dependencies installed. It needs a C++17 compiler, bison, flex, LZ4 and zlib development files, Git, curl, and Python 3. The build directory in this example is created by the script.

```sh
tools/build-package.sh 18.7 "$PWD/results/ci/local-pg18.7"
```

Choose the archive for your exact PostgreSQL patch release and architecture. Verify its checksum alongside the archive. On macOS, use `shasum -a 256 -c` for the checksum step. Stop the target server before installing the package.

```sh
archive=pg_prism-0.1.9-dev-pg18.7-linux-amd64.tar.gz
sha256sum -c "$archive.sha256"
tar -xzf "$archive"
"./${archive%.tar.gz}/install.sh" /path/to/pg_config
```

Use an account with write access to both PostgreSQL install directories. The installer checks the PostgreSQL version, platform, runtime requirements, and payload hashes. Installation errors restore replaced files from temporary backups. For a later rollback after a successful install, keep the earlier compatible archive or a backup of the previous installation.

Both PostgreSQL modules load one DuckDB 2.0.1 library from `$(pg_config --pkglibdir)/pg_prism/` by a module-relative path. The installer leaves any DuckDB library in the parent directory alone. The macOS adapter links LZ4 statically, and Linux uses the operating system's LZ4 and C++ runtime. Quack and httpfs live under `$(pg_config --sharedir)/extension/pg_prism/`. The build verifies the hashes of the official platform-specific assets, and DuckDB verifies their signatures at load time.

## Preparing a GitHub release

Tagged builds require a clean checkout and a tag matching `v<VERSION>`. Use the archives and checksums from that tag's completed CI matrix for the preview release. Each archive contains `BUILD-MANIFEST.txt` with build versions, source commits, upstream asset hashes, and the minimum platform version. [Changelog](../CHANGELOG.md) · [Third-party notices](../THIRD_PARTY_NOTICES.md)

Enable private vulnerability reporting on the GitHub repository before publishing and verify the report link in the Security tab. [Security policy](../SECURITY.md) · [GitHub private vulnerability reporting](https://docs.github.com/en/code-security/security-advisories/working-with-repository-security-advisories/configuring-private-vulnerability-reporting-for-a-repository)
