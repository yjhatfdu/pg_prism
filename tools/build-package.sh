#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 2 && ( $# != 3 || $3 != --build-only ) ]]; then
    echo "Usage: $0 POSTGRES_VERSION NEW_WORK_DIRECTORY [--build-only]" >&2
    exit 2
fi
pg_version=$1
case "$pg_version" in
    19.0) pg_sha=a89fd70efbad6a08c7dbed8d4872e3af30170d9e5ca9dc7906523be95b4e692d ;;
    18.7) pg_sha=441dfae4280cae3e0425e5f876f80559fb0731c140f1aae22b3e5a54d0411bfd ;;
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
        httpfs_sha=883b9f2626acd76c4fbe30aa452101465ad0e46adc1fe26b6c36447743b3ba17
        quack_sha=7cb5adaf7f5bd9237fe3d85e85d75849bb97adb38bbddd6f324b6db6b11cc6c1
        suffix=dylib
        rpath=@loader_path/pg_prism
        lz4_archive="$(pkg-config --variable=libdir liblz4)/liblz4.a"
        [[ -f $lz4_archive ]] || { echo "Static LZ4 library not found: $lz4_archive" >&2; exit 1; }
        adapter_dependencies="-lc++ $lz4_archive"
        ;;
    "Linux x86_64")
        platform=linux_amd64
        duckdb_sha=e25502612fed533a243b61f23a2a574daad030e7e88906222a5f0ab30d06769e
        httpfs_sha=b66f800b84197768a9cc4d65c293d824c94f37f04b3d640c970d2e79aad8f7b0
        quack_sha=3b6d81cbde2e5296ad389fed6a880fad5e331a3f6c6237a7c4c9fe5c91d91a5d
        ;;
    "Linux aarch64")
        platform=linux_arm64
        duckdb_sha=811e8b4d0226f5e531f583aadc798070ffb33b350e3823be563a2ebeb2c68593
        httpfs_sha=d8bb1c0ecb28ca10c6be7d293f1518875bd1f0054beda8b5ffdde3b4436cbac3
        quack_sha=72d5548f690e09fbd3d19d30475cb024f3c667989c79c3237e3f8478a7523c9b
        ;;
    *) echo "Unsupported build host: $(uname -s) $(uname -m)" >&2; exit 2 ;;
esac
if [[ $platform == linux_* ]]; then
    suffix=so
    rpath="'\$\$ORIGIN/pg_prism'"
    adapter_dependencies="-lstdc++ $(pkg-config --libs liblz4)"
fi

repo=$(cd "$(dirname "$0")/.." && pwd)
project_version=$(cat "$repo/VERSION")
[[ $project_version =~ ^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?$ ]]
source_commit=$(git -C "$repo" rev-parse HEAD)
source_state=clean
[[ -z $(git -C "$repo" status --porcelain) ]] || source_state=modified
source_tag=$(git -C "$repo" describe --tags --exact-match HEAD 2>/dev/null || true)
if [[ ${GITHUB_REF_TYPE:-} == tag ]]; then
    tag_commit=$(git -C "$repo" rev-parse --verify "refs/tags/v$project_version^{commit}" 2>/dev/null || true)
    if [[ $source_state != clean || ${GITHUB_REF_NAME:-} != "v$project_version" || $tag_commit != "$source_commit" ]]; then
        echo "A tagged build requires a clean checkout and a tag matching VERSION (v$project_version)." >&2
        exit 1
    fi
    source_tag=$GITHUB_REF_NAME
fi
mkdir -p "$(dirname "$2")"
mkdir "$2"
work=$(cd "$2" && pwd)
pg_prefix=$work/pg
pg_config=$pg_prefix/bin/pg_config
make_bin=${MAKE:-make}
jobs=${JOBS:-4}
arch_label=${platform/_/-}
package_name=pg_prism-$project_version-pg$pg_version-$arch_label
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
(cd "$work/extensions" && printf '%s  %s\n' "$httpfs_sha" httpfs.duckdb_extension \
    "$quack_sha" quack.duckdb_extension | shasum -a 256 -c -)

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
    PG_DUCKDB_LINK_FLAGS="-Wl,-rpath,$rpath -L$adapter_libdir -lduckdb $adapter_dependencies")
cp "$repo/Makefile" "$repo/pg_prism.control" "$repo/VERSION" "$work/prism/"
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
mkdir "$package/lib/pg_prism"
mv "$package/lib/$duckdb_lib" "$package/lib/pg_prism/"
mv "$stage$("$pg_config" --sharedir)/extension" "$package/share/extension"
install -m 755 "$repo/tools/install-package.sh" "$package/install.sh"
if [[ $platform == linux_* ]]; then
    for module in pg_duckdb pg_prism; do
        dynamic_section=$(readelf -d "$package/lib/$module.so")
        if [[ $dynamic_section != *'[$ORIGIN/pg_prism]'* ]]; then
            echo "$module.so must use a module-relative DuckDB library path" >&2
            exit 1
        fi
    done
    glibc_min=$(find "$package/lib" "$package/share/extension/pg_prism" -type f -exec readelf -V {} \; |
        awk '/Version needs section/{needs=1} /Version symbols section|Version definition section/{needs=0} needs' |
        sed -n 's/.*Name: GLIBC_\([0-9][0-9.]*\).*/\1/p' | sort -V | tail -1)
    [[ -n $glibc_min ]]
else
    for module in pg_duckdb pg_prism; do
        load_commands=$(otool -l "$package/lib/$module.dylib")
        [[ $load_commands == *'path @loader_path/pg_prism (offset '* ]] ||
            { echo "$module.dylib must use a module-relative DuckDB library path" >&2; exit 1; }
        otool -L "$package/lib/$module.dylib" |
            awk 'NR > 1 && $1 !~ /^\/usr\/lib\// &&
                 $1 !~ /^\/System\/Library\// && $1 != "@rpath/libduckdb.dylib" {
                     print "Unexpected module dependency: " $1 > "/dev/stderr"
                     invalid = 1
                 }
                 END { exit invalid }'
    done
    macos_min=$(find "$package/lib" "$package/share/extension/pg_prism" -type f -exec otool -l {} \; |
        awk '$1=="minos" {print $2} $1=="cmd" && $2=="LC_VERSION_MIN_MACOSX" {old=1; next} old && $1=="version" {print $2; old=0}' |
        sort -V | tail -1)
    [[ -n $macos_min ]]
fi
cp "$repo/LICENSE" "$repo/THIRD_PARTY_NOTICES.md" "$package/"
cp -R "$repo/licenses" "$package/"
cp "$pg_source/COPYRIGHT" "$package/licenses/Build-PostgreSQL.txt"
duck_notices=$adapter/third_party/duckdb
(
    cd "$duck_notices"
    find third_party src/include/duckdb/storage/compression -type f \
        \( -iname 'license*' -o -iname 'copyright*' -o -iname 'notice*' -o -iname 'copying*' \) -print |
        while IFS= read -r file; do
            dst="$package/licenses/DuckDB-vendored/$file"
            mkdir -p "$(dirname "$dst")"
            cp "$file" "$dst"
        done
)
{
    printf 'pg_prism release: %s\n' "$project_version"
    printf 'PostgreSQL version: %s\nHost: %s %s\nDuckDB platform: %s\n' \
        "$pg_version" "$(uname -s)" "$(uname -m)" "$platform"
    printf 'pg_prism commit: %s\npg_duckdb commit: %s\nDuckDB version: %s\nDuckDB commit: %s\n' \
        "$source_commit" "$adapter_commit" "$duckdb_version" "$duckdb_commit"
    printf 'pg_prism checkout: %s\nGit tag: %s\n' "$source_state" "${source_tag:--}"
    printf 'Quack commit: 3bc63c01f80a13d57ca02a721dd13908c1d934c1\nhttpfs commit: f71cfdb4bff85b9e15b1f3b842d9aa395aff0167\n'
    printf 'LZ4 version: %s\n' "$(pkg-config --modversion liblz4)"
    if [[ $platform == linux_* ]]; then
        printf 'Minimum glibc: %s\n' "$glibc_min"
    else
        printf 'Minimum macOS: %s\nStatic LZ4 SHA-256: %s\n' "$macos_min" \
            "$(shasum -a 256 "$lz4_archive" | awk '{print $1}')"
    fi
    printf '%s\n\n' "$("$pg_config" --configure)"
    (cd "$work" && shasum -a 256 "$pg_archive" "$duckdb_archive" extensions/*.duckdb_extension)
} > "$package/BUILD-MANIFEST.txt"
(cd "$package" && find lib share -type f -print | LC_ALL=C sort |
    while IFS= read -r file; do shasum -a 256 "$file"; done > SHA256SUMS)
COPYFILE_DISABLE=1 tar -czf "$work/artifacts/$package_name.tar.gz" -C "$work" "$package_name"
(cd "$work/artifacts" && shasum -a 256 "$package_name.tar.gz" > "$package_name.tar.gz.sha256")

if [[ ${3:-} != --build-only ]]; then
    "$repo/tools/test-package.sh" "$work/artifacts/$package_name.tar.gz" "$pg_config" "$work/logs"
fi
