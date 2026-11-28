#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 2 ]]; then
    echo "Usage: $0 POSTGRES_VERSION NEW_WORK_DIRECTORY" >&2
    exit 2
fi
pg_version=$1
case "$pg_version" in
    19.0) pg_sha=a89fd70efbad6a08c7dbed8d4872e3af30170d9e5ca9dc7906523be95b4e692d ;;
    18.0) pg_sha=0d5b903b1e5fe361bca7aa9507519933773eb34266b1357c4e7780fdee6d6078 ;;
    *) echo "Unsupported source version: $pg_version" >&2; exit 2 ;;
esac
duckdb_version=v2.0.1
adapter_tag=v1.2.2
adapter_commit=4e921ffbe4a16b3caec6cf24ca0151fa9d88032d
duckdb_commit=8d78114e90a53823803660bf821f6073ac87da8c
case "$(uname -s) $(uname -m)" in
    "Darwin arm64")
        platform=osx_arm64
        duckdb_sha=d71e4800350f1135bc3f80a2e5cbcc01e199ca03759edf5a376db308b514b341
        suffix=dylib
        rpath=@loader_path
        cxx_runtime=-lc++
        ;;
    "Linux x86_64")
        platform=linux_amd64
        duckdb_sha=e25502612fed533a243b61f23a2a574daad030e7e88906222a5f0ab30d06769e
        ;;
    "Linux aarch64")
        platform=linux_arm64
        duckdb_sha=811e8b4d0226f5e531f583aadc798070ffb33b350e3823be563a2ebeb2c68593
        ;;
    *) echo "Unsupported build host: $(uname -s) $(uname -m)" >&2; exit 2 ;;
esac
if [[ $platform == linux_* ]]; then
    suffix=so
    rpath="'\$\$ORIGIN'"
    cxx_runtime=-lstdc++
fi

repo=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$(dirname "$2")"
mkdir "$2"
work=$(cd "$2" && pwd)
pg_prefix=$work/pg
pg_config=$pg_prefix/bin/pg_config
make_bin=${MAKE:-make}
jobs=${JOBS:-4}
arch_label=${platform/_/-}
package_name=pg_prism-pg$pg_version-$arch_label
pg_archive=postgresql-$pg_version.tar.bz2
duckdb_archive=duckdb-shared-libs-$arch_label.tar.gz
mkdir "$work/logs" "$work/duckdb" "$work/extensions" "$work/artifacts" "$work/prism"

download() {
    curl --fail --silent --show-error --location --retry 3 "$1" -o "$2"
}

logged() {
    local name=$1
    shift
    echo "==> $name"
    if ! "$@" > "$work/logs/$name.log" 2>&1; then
        tail -100 "$work/logs/$name.log" >&2
        return 1
    fi
}

download "https://ftp.postgresql.org/pub/source/v$pg_version/$pg_archive" "$work/$pg_archive"
download "https://github.com/duckdb/duckdb/releases/download/$duckdb_version/$duckdb_archive" "$work/$duckdb_archive"
(cd "$work" && printf '%s  %s\n' "$pg_sha" "$pg_archive" "$duckdb_sha" "$duckdb_archive" | shasum -a 256 -c -)
tar -xf "$work/$pg_archive" -C "$work"
tar -xf "$work/$duckdb_archive" -C "$work/duckdb"
for extension in quack httpfs; do
    download "https://extensions.duckdb.org/$duckdb_version/$platform/$extension.duckdb_extension.gz" \
        "$work/extensions/$extension.gz"
    gzip -dc "$work/extensions/$extension.gz" > "$work/extensions/$extension.duckdb_extension"
done

pg_source=$work/postgresql-$pg_version
(
    cd "$pg_source"
    logged configure ./configure --prefix="$pg_prefix" --without-icu --without-readline --with-lz4
    logged postgresql "$make_bin" -j "$jobs"
    logged postgresql-install "$make_bin" install
)
[[ $("$pg_config" --version) == "PostgreSQL $pg_version" ]]

adapter=$work/pg_duckdb
logged adapter-clone git clone --depth 1 --branch "$adapter_tag" https://github.com/duckdb/pg_duckdb.git "$adapter"
logged adapter-submodule git -C "$adapter" submodule update --init --depth 1 third_party/duckdb
[[ $(git -C "$adapter" rev-parse HEAD) == "$adapter_commit" ]]
[[ $(git -C "$adapter/third_party/duckdb" rev-parse HEAD) == "$duckdb_commit" ]]
logged adapter-patch git -C "$adapter" apply "$repo/patches/pg_duckdb-prism-executor.patch"

duckdb_lib=libduckdb.$suffix
adapter_libdir=$adapter/third_party/duckdb/build/release/src
mkdir -p "$adapter_libdir"
cp "$work/duckdb/$duckdb_lib" "$adapter_libdir/$duckdb_lib"
# Use module-relative paths without PGXS injecting the temporary PostgreSQL prefix.
adapter_args=(PG_CONFIG="$pg_config" enable_rpath=no FULL_DUCKDB_LIB="$adapter_libdir/$duckdb_lib"
    PG_DUCKDB_LINK_FLAGS="-Wl,-rpath,$rpath -L$adapter_libdir -lduckdb $cxx_runtime $(pkg-config --libs liblz4)")
cp "$repo/Makefile" "$repo/pg_prism.control" "$work/prism/"
mkdir "$work/prism/src"
cp "$repo"/src/*.c "$repo"/src/*.h "$work/prism/src/"
cp -R "$repo/sql" "$work/prism/"
prism_args=(PG_CONFIG="$pg_config" enable_rpath=no DUCKDB_INCLUDEDIR="$work/duckdb" DUCKDB_LIBDIR="$work/duckdb"
    DUCKDB_RPATH="$rpath" DUCKDB_BUNDLE_DIR="$work/extensions")

stage=$work/stage
logged adapter-build "$make_bin" -C "$adapter" -j "$jobs" "${adapter_args[@]}"
logged prism-build "$make_bin" -C "$work/prism" -j "$jobs" "${prism_args[@]}"
logged adapter-install "$make_bin" -C "$adapter" "${adapter_args[@]}" DESTDIR="$stage" install
logged prism-install "$make_bin" -C "$work/prism" "${prism_args[@]}" DESTDIR="$stage" install

package=$work/$package_name
mkdir -p "$package/share"
mv "$stage$("$pg_config" --pkglibdir)" "$package/lib"
mv "$stage$("$pg_config" --sharedir)/extension" "$package/share/extension"
install -m 755 "$repo/tools/install-package.sh" "$package/install.sh"
if [[ $platform == linux_* ]]; then
    for module in pg_duckdb pg_prism; do
        dynamic_section=$(readelf -d "$package/lib/$module.so")
        if [[ $dynamic_section != *'[$ORIGIN]'* ]]; then
            echo "$module.so must use a module-relative DuckDB library path" >&2
            exit 1
        fi
    done
fi
mkdir "$package/notices"
cp "$adapter/LICENSE" "$package/notices/pg_duckdb-LICENSE"
cp "$adapter/third_party/duckdb/LICENSE" "$package/notices/duckdb-LICENSE"
cp "$pg_source/COPYRIGHT" "$package/notices/postgresql-COPYRIGHT"
{
    printf 'PostgreSQL version: %s\nHost: %s %s\nDuckDB platform: %s\n' \
        "$pg_version" "$(uname -s)" "$(uname -m)" "$platform"
    printf 'pg_prism commit: %s\npg_duckdb commit: %s\nDuckDB version: %s\nDuckDB commit: %s\n' \
        "$(git -C "$repo" rev-parse HEAD)" "$adapter_commit" "$duckdb_version" "$duckdb_commit"
    printf 'pg_prism checkout: %s\n' "$(if [[ -n $(git -C "$repo" status --porcelain) ]]; then echo modified; else echo clean; fi)"
    printf '%s\n\n' "$("$pg_config" --configure)"
    (cd "$work" && shasum -a 256 "$pg_archive" "$duckdb_archive" extensions/*.duckdb_extension)
} > "$package/BUILD-MANIFEST.txt"
COPYFILE_DISABLE=1 tar -czf "$work/artifacts/$package_name.tar.gz" -C "$work" "$package_name"
(cd "$work/artifacts" && shasum -a 256 "$package_name.tar.gz" > "$package_name.tar.gz.sha256")

mkdir "$work/smoke-install"
tar -xzf "$work/artifacts/$package_name.tar.gz" -C "$work/smoke-install"
"$work/smoke-install/$package_name/install.sh" "$pg_config"
for test_name in application explain cost_routing routing sql_activation multi_database; do
    logged "test-$test_name" python3 "$repo/test/$test_name.py" --pg-bin "$pg_prefix/bin"
    cat "$work/logs/test-$test_name.log"
done
