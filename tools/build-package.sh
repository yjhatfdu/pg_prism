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
repo=$(cd "$(dirname "$0")/.." && pwd)
source "$repo/tools/dependencies.sh"
platform=$(prism_host_platform)
prism_dependency_assets "$platform"
if [[ $platform == osx_arm64 ]]; then
    lz4_archive="$(pkg-config --variable=libdir liblz4)/liblz4.a"
    [[ -f $lz4_archive ]] || { echo "Static LZ4 library not found: $lz4_archive" >&2; exit 1; }
fi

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
package_name=pg_prism-$project_version-pg$pg_version-$arch_label
pg_archive=postgresql-$pg_version.tar.bz2
deps_cache=${DEPS_DIR:-$work/dependencies}
deps_build=$work/deps-build
mkdir "$work/logs" "$work/artifacts" "$work/prism"

logged() {
    local name=$1
    shift
    echo "==> $name"
    if ! "$@" > "$work/logs/$name.log" 2>&1; then
        tail -100 "$work/logs/$name.log" >&2
        return 1
    fi
}

prism_download "https://ftp.postgresql.org/pub/source/v$pg_version/$pg_archive" "$work/$pg_archive"
(cd "$work" && printf '%s  %s\n' "$pg_sha" "$pg_archive" | shasum -a 256 -c -)
tar -xf "$work/$pg_archive" -C "$work"
logged dependencies bash "$repo/tools/dependencies.sh" fetch "$platform" "$deps_cache"
deps_cache=$(cd "$deps_cache" && pwd)
logged dependency-cache-test bash "$repo/test/dependency_cache.sh" "$platform" "$deps_cache" "$make_bin"

pg_source=$work/postgresql-$pg_version
(
    cd "$pg_source"
    logged configure ./configure --prefix="$pg_prefix" --without-icu --without-readline --with-lz4
    logged postgresql "$make_bin" -j "$jobs"
    logged postgresql-install "$make_bin" install
)
[[ $("$pg_config" --version) == "PostgreSQL $pg_version" ]]

cp "$repo/Makefile" "$repo/pg_prism.control" "$repo/VERSION" "$work/prism/"
mkdir "$work/prism/src" "$work/prism/tools" "$work/prism/patches"
cp "$repo"/src/*.c "$repo"/src/*.cpp "$repo"/src/*.h "$work/prism/src/"
cp "$repo/tools/dependencies.sh" "$work/prism/tools/"
cp "$repo/patches/pg_duckdb-prism-executor.patch" "$work/prism/patches/"
cp -R "$repo/sql" "$work/prism/"
prism_args=(PG_CONFIG="$pg_config" DEPS_DIR="$deps_cache" DEPS_BUILD_DIR="$deps_build")

stage=$work/stage
logged prism-build "$make_bin" -C "$work/prism" -j "$jobs" "${prism_args[@]}"
logged prism-install "$make_bin" -C "$work/prism" "${prism_args[@]}" DESTDIR="$stage" install

package=$work/$package_name
mkdir -p "$package/share"
mv "$stage$("$pg_config" --pkglibdir)" "$package/lib"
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
duck_notices=$deps_build/pg_duckdb/third_party/duckdb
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
    (cd "$work" && shasum -a 256 "$pg_archive")
    (cd "$deps_cache" && shasum -a 256 "${dep_files[@]}")
} > "$package/BUILD-MANIFEST.txt"
(cd "$package" && find lib share -type f -print | LC_ALL=C sort |
    while IFS= read -r file; do shasum -a 256 "$file"; done > SHA256SUMS)
COPYFILE_DISABLE=1 tar -czf "$work/artifacts/$package_name.tar.gz" -C "$work" "$package_name"
(cd "$work/artifacts" && shasum -a 256 "$package_name.tar.gz" > "$package_name.tar.gz.sha256")

if [[ ${3:-} != --build-only ]]; then
    "$repo/tools/test-package.sh" "$work/artifacts/$package_name.tar.gz" "$pg_config" "$work/logs"
fi
